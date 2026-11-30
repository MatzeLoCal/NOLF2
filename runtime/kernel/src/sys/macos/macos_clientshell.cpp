// ----------------------------------------------------------------------- //
//
// MODULE  : macos_clientshell.cpp
//
// PURPOSE : Null IClientShell for the macOS engine bring-up (Phases 1-2).
//
//           The engine requires an IClientShell implementation: CClientMgr::Init
//           dereferences the `i_client_shell` holder (OnEngineInitialized), and
//           the frame loop calls PreUpdate/Update/PostUpdate on it every tick
//           (~49 call sites across the client). The real shell is the game's
//           ClientShellDLL (Phase 3, not built yet), so this is a no-op stand-in.
//
//           IClientShellStub (sdk/inc/iclientshell.h) supplies empty bodies for
//           every callback. We override two:
//             - OnEngineInitialized: return LT_OK (the stub default LT_ERROR
//               would shut the engine down) AND bring up the renderer via
//               SetRenderMode, which the real client shell is responsible for.
//             - Update: drive a present each frame so the GL renderer's output
//               is visible (Phase 2 first pixel; no world/camera yet).
//
// ----------------------------------------------------------------------- //

#include "bdefs.h"
#include "iclientshell.h"
#include "iltclient.h"
#include "iltmessage.h"      // ILTMessage_Read (dynamic occluder volume SFX message)
#include "iltcommon.h"       // ILTCommon::GetObjectFlags (USRFLG_VISIBLE on the volume)
#include "ltobjectcreate.h"   // full ObjectCreateStruct (headers only forward-declare it)
#include "icommandlineargs.h"
#include "sys/shared/world_renderdata.h"   // world bounds for the bring-up orbit camera
#include "ltmacwindow.h"           // LTMacWin_GetSize (actual drawable size)

#include <stdio.h>
#include <math.h>
#include <vector>

// Defines the global g_pLTClient and its interface-DB holder (resolves to the
// engine's CLTClient). We use it to drive render mode + presentation.
SETUP_GPLTCLIENT();

// Command line access (for the -world integration test hook below).
static ICommandLineArgs *command_line_args;
define_holder(ICommandLineArgs, command_line_args);

class CNullClientShell : public IClientShellStub
{
public:
    declare_interface(CNullClientShell);

    virtual LTRESULT OnEngineInitialized(RMode *pMode, LTGUID *pAppGuid)
    {
        // Bring up the (GL) renderer for the engine's default mode. In the real
        // game the client shell owns this call; here we just kick it so the
        // window gets a live render context and CClientMgr::Init can complete.
        if (g_pLTClient)
            g_pLTClient->SetRenderMode(pMode);
        return LT_OK;
    }

    // World-entry hook: note that a world is live so Update() starts rendering
    // it through the bring-up orbit camera.
    virtual void OnEnterWorld()
    {
        m_bInWorld = true;
        fprintf(stderr, "[mac] OnEnterWorld\n");
    }

    virtual void OnExitWorld()
    {
        m_bInWorld = false;
        m_hCamera = 0;   // engine owns/frees client objects with the world
        m_aDynVolumes.clear();   // their objects went with the world
    }

    // Render one frame of the loaded world through an orbiting camera (the
    // renderer draws via RenderScene). Returns false if not possible yet.
    bool RenderWorldFrame()
    {
        if (!m_bInWorld || !g_pLTClient || !RWorld_IsLoaded())
            return false;

        if (!m_hCamera)
        {
            ObjectCreateStruct ocs;
            ocs.Clear();
            ocs.m_ObjectType = OT_CAMERA;
            m_hCamera = g_pLTClient->CreateObject(&ocs);
            if (!m_hCamera)
                return false;

            // Fill the whole drawable (backing pixels). 90° horizontal FOV,
            // vertical derived from the real aspect ratio.
            int nW = 640, nH = 480;
            LTMacWin_GetSize(&nW, &nH);
            if (nW <= 0 || nH <= 0) { nW = 640; nH = 480; }
            const float kFovX = 1.5708f;
            float fFovY = 2.0f * atanf(tanf(kFovX * 0.5f) * ((float)nH / (float)nW));
            g_pLTClient->SetCameraFOV(m_hCamera, kFovX, fFovY);
            g_pLTClient->SetCameraRect(m_hCamera, true, 0, 0, nW, nH);
            fprintf(stderr, "[mac] camera created (%dx%d drawable)\n", nW, nH);

            // LT_TEST_SPRITE="file x y z sx sy": create a client sprite via the
            // full engine pipeline (CSpriteMgr .spr load + tracker) so the GL
            // sprite pass can be exercised without the game shell.
            if (const char *pTest = getenv("LT_TEST_SPRITE"))
            {
                char sFile[128]; float fX, fY, fZ, fSX, fSY;
                if (sscanf(pTest, "%127s %f %f %f %f %f", sFile, &fX, &fY, &fZ, &fSX, &fSY) == 6)
                {
                    ObjectCreateStruct sprOcs;
                    sprOcs.Clear();
                    sprOcs.m_ObjectType = OT_SPRITE;
                    sprOcs.m_Flags = FLAG_VISIBLE;
                    sprOcs.m_Pos.Init(fX, fY, fZ);
                    sprOcs.m_Scale.Init(fSX, fSY, 1.0f);
                    strncpy(sprOcs.m_Filename, sFile, sizeof(sprOcs.m_Filename) - 1);
                    HLOCALOBJ hSprite = g_pLTClient->CreateObject(&sprOcs);
                    fprintf(stderr, "[mac] test sprite '%s' @(%.0f %.0f %.0f) scale=(%.2f %.2f): %s\n",
                            sFile, fX, fY, fZ, fSX, fSY, hSprite ? "OK" : "FAILED");
                }
            }
        }

        // Slow orbit INSIDE the level (deep enough to see interiors), looking
        // at the world centre. LT_CAM_TARGET="x y z" [+ LT_CAM_DIST=<units>]
        // orbits a fixed point instead (bring-up: aim at a known object).
        LTVector vCenter, vHalfDims;
        RWorld_GetBounds(vCenter, vHalfDims);
        float fRadius = LTMAX(vHalfDims.x, vHalfDims.z) * 0.30f + 64.0f;
        float fHeight = vHalfDims.y * 0.10f;

        static int s_nHaveTarget = -1;
        static LTVector s_vTarget;
        static float s_fDist = 200.0f;
        static float s_fHeight = -10000.0f;   // sentinel: default = dist * 0.25
        if (s_nHaveTarget < 0)
        {
            const char *pTarget = getenv("LT_CAM_TARGET");
            s_nHaveTarget = (pTarget &&
                sscanf(pTarget, "%f %f %f", &s_vTarget.x, &s_vTarget.y, &s_vTarget.z) == 3) ? 1 : 0;
            const char *pDist = getenv("LT_CAM_DIST");
            if (pDist) s_fDist = (float)atof(pDist);
            const char *pHeight = getenv("LT_CAM_HEIGHT");   // negative = look up
            if (pHeight) s_fHeight = (float)atof(pHeight);
        }
        if (s_nHaveTarget == 1)
        {
            vCenter = s_vTarget;
            fRadius = s_fDist;
            fHeight = (s_fHeight > -9999.0f) ? s_fHeight : s_fDist * 0.25f;
        }

        m_fOrbitAngle += 0.004f;
        LTVector vPos(vCenter.x + sinf(m_fOrbitAngle) * fRadius,
                      vCenter.y + fHeight,
                      vCenter.z + cosf(m_fOrbitAngle) * fRadius);

        LTVector vForward = vCenter - vPos;
        vForward.Norm();
        LTRotation rRot(vForward, LTVector(0.0f, 1.0f, 0.0f));
        g_pLTClient->SetObjectPosAndRotation(m_hCamera, &vPos, &rRot);

        UpdateDynamicOccluders(vPos);

        if (g_pLTClient->Start3D() != LT_OK)
            return false;
        g_pLTClient->RenderCamera(m_hCamera, 0.016f);
        g_pLTClient->End3D(END3D_CANDRAWCONSOLE);
        g_pLTClient->FlipScreen(0);
        return true;
    }

    // Present every frame. With no world/camera yet this shows the renderer's
    // clear colour (Phase 2 first pixel) via FlipScreen -> RenderStruct::SwapBuffers.
    virtual void Update()
    {
        // Phase-3 integration test: if "-world <name>" was passed, start a
        // local (single-player) game once. This drives the whole server-side
        // chain: StartupLocal -> LoadBinaries (dlopen Object.lto) ->
        // DoStartWorld (load + run the world). One-shot; runs on the first
        // engine Update tick so the engine is fully initialised.
        static bool s_bTriedStartGame = false;
        if (!s_bTriedStartGame)
        {
            s_bTriedStartGame = true;
            const char* pWorld = command_line_args ? command_line_args->FindArgDash("world") : 0;
            if (pWorld && g_pLTClient)
            {
                StartGameRequest req;
                req.m_Type = STARTGAME_NORMAL;
                LTStrCpy(req.m_WorldName, pWorld, sizeof(req.m_WorldName));
                fprintf(stderr, "[mac] StartGame(NORMAL, '%s')...\n", pWorld);
                LTRESULT dResult = g_pLTClient->StartGame(&req);
                fprintf(stderr, "[mac] StartGame -> 0x%X %s\n", (unsigned)dResult,
                        dResult == LT_OK ? "(LT_OK)" : "(FAILED)");
            }
        }

        // In-world: render through the orbit camera; otherwise just present the
        // renderer's bring-up clear so the window stays alive.
        if (!RenderWorldFrame() && g_pLTClient)
            g_pLTClient->FlipScreen(0);
    }

    // ★ DYNAMIC OCCLUDERS, AS THE GAME DRIVES THEM (§143). Since the renderer
    // honours the level's occluders, this test shell must switch them like the
    // real client does, or every DynamicOccluderVolume's occluders stay ON and
    // cut holes in what the orbit camera sees. The game:
    //   CDynamicOccluderVolumeFX::Init -- the volume's occluders OFF at creation
    //     (message: u8 SFX_DYNAMIC_OCCLUDER_ID=53, u8 n, u32 id x n, u8 m, u8 group x m)
    //   CPlayerMgr::UpdateDynamicOccluders -- every frame, a volume whose container
    //     holds the camera position (and carries USRFLG_VISIBLE) is ENABLED: its
    //     occluders on, its render groups off; every other volume the reverse.
    // Constants are the game's (SFXMsgIds.h, ClientServerShared.h) -- this shell
    // exists only to stand in for it.
    virtual void SpecialEffectNotify(HLOCALOBJ hObj, ILTMessage_Read *pMsg)
    {
        if (!hObj || !pMsg || !g_pLTClient)
            return;
        if (pMsg->Readuint8() != 53)   // SFX_DYNAMIC_OCCLUDER_ID
            return;
        DynVolume cVol;
        cVol.m_hObj = hObj;
        const uint32 nIds = pMsg->Readuint8();
        for (uint32 i = 0; i < nIds; ++i)
            cVol.m_aIds.push_back(pMsg->Readuint32());
        const uint32 nGroups = pMsg->Readuint8();
        for (uint32 i = 0; i < nGroups; ++i)
            cVol.m_aGroups.push_back(pMsg->Readuint8());
        for (size_t i = 0; i < cVol.m_aIds.size(); ++i)
            g_pLTClient->SetOccluderEnabled(cVol.m_aIds[i], false);
        m_aDynVolumes.push_back(cVol);
        fprintf(stderr, "[mac] dynamic occluder volume: %u occluders off, %u render groups\n",
                (uint32)cVol.m_aIds.size(), (uint32)cVol.m_aGroups.size());
    }

    void UpdateDynamicOccluders(const LTVector &vCamPos)
    {
        if (m_aDynVolumes.empty() || !g_pLTClient)
            return;
        HOBJECT aContainers[64];
        const uint32 nContainers = g_pLTClient->GetPointContainers(&vCamPos, aContainers, 64);
        for (size_t v = 0; v < m_aDynVolumes.size(); ++v)
        {
            DynVolume &cVol = m_aDynVolumes[v];
            bool bInside = false;
            for (uint32 c = 0; c < nContainers && c < 64; ++c)
            {
                if (aContainers[c] != cVol.m_hObj)
                    continue;
                uint32 nUser = 1;   // USRFLG_VISIBLE
                g_pLTClient->Common()->GetObjectFlags(aContainers[c], OFT_User, nUser);
                bInside = (nUser & 1) != 0;
            }
            if (bInside == cVol.m_bEnabled)
                continue;
            cVol.m_bEnabled = bInside;
            for (size_t i = 0; i < cVol.m_aGroups.size(); ++i)
                g_pLTClient->SetObjectRenderGroupEnabled(cVol.m_aGroups[i], !bInside);
            for (size_t i = 0; i < cVol.m_aIds.size(); ++i)
                g_pLTClient->SetOccluderEnabled(cVol.m_aIds[i], bInside);
        }
    }

private:
    struct DynVolume
    {
        HLOCALOBJ m_hObj = 0;
        std::vector<uint32> m_aIds;
        std::vector<uint8>  m_aGroups;
        bool m_bEnabled = false;
    };
    std::vector<DynVolume> m_aDynVolumes;

    bool     m_bInWorld    = false;
    HLOCALOBJ m_hCamera    = 0;
    float    m_fOrbitAngle = 0.0f;
};

// Registers a single "Default" instance with the interface manager so the
// engine's `define_holder(IClientShell, i_client_shell)` resolves to it. Compiled
// directly into the EXE, so the static registrar is not dead-stripped.
define_interface(CNullClientShell, IClientShell);

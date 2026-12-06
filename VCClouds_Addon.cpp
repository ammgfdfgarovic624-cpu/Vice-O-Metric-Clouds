// VCClouds_Addon.cpp - ReShade addon (build as 32-bit, name it VCClouds.addon32)
//
// Reads a small shared-memory block that the IVSDKDotNet script (VCClouds_Bridge.cs)
// fills every frame, turns the camera rotation into a basis, and writes everything
// into the hidden g_* uniforms of VCClouds.fx.
//
// Shared memory layout (floats), mapping name "Local\VCClouds_Bridge":
//   [0] magic = 1234   [1] frame counter   [2..4] cam pos   [5..7] cam rot (deg: pitch, roll, heading)
//   [8] vertical FOV (deg)   [9] hour of day (0..24, fractional)   [10] current weather id (0..9)

#include <reshade.hpp>
#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" __declspec(dllexport) const char *NAME = "VCClouds Bridge";
extern "C" __declspec(dllexport) const char *DESCRIPTION = "Feeds camera, time and sun data from the game into VCClouds.fx";

namespace
{
    constexpr const char *kMapName = "Local\\VCClouds_Bridge";
    constexpr float kDeg2Rad = 0.017453292519943295f;

    struct Config
    {
        float yawSign = 1.0f;      // heading -> math yaw: yaw = yawSign * heading + yawOffset
        float yawOffset = 90.0f;   // GTA heading 0 = north (+Y); math yaw 90 = north
        float pitchSign = 1.0f;
        float fovMul = 1.0f;
        float weatherFadeSec = 30.0f;   // cross-fade time when the game weather changes
    } g_cfg;

    HANDLE g_map = nullptr;
    const volatile float *g_data = nullptr;
    DWORD g_lastOpenTry = 0;
    float g_lastCounter = -1.0f;
    DWORD g_lastChange = 0;

    // weather cross-fade state
    int g_wFrom = -1, g_wTo = -1;
    DWORD g_wStart = 0;

    struct Handles
    {
        reshade::api::effect_runtime *rt = nullptr;
        reshade::api::effect_uniform_variable alive = {}, pos = {}, right = {}, up = {}, fwd = {}, fov = {}, hour = {};
        reshade::api::effect_uniform_variable wFrom = {}, wTo = {}, wBlend = {};   // optional
        bool ok = false;
        DWORD lastTry = 0;
    } g_h;

    void load_config(HMODULE module)
    {
        char path[MAX_PATH] = {};
        GetModuleFileNameA(module, path, MAX_PATH);
        char *dot = strrchr(path, '.');
        if (dot == nullptr || (dot - path) + 5 > MAX_PATH)
            return;
        memcpy(dot, ".ini", 5);

        auto rd = [&](const char *key, float def) {
            char buf[64] = {};
            char dflt[64];
            snprintf(dflt, sizeof(dflt), "%g", def);
            GetPrivateProfileStringA("Bridge", key, dflt, buf, sizeof(buf), path);
            return static_cast<float>(atof(buf));
        };
        g_cfg.yawSign = rd("YawSign", 1.0f);
        g_cfg.yawOffset = rd("YawOffset", 90.0f);
        g_cfg.pitchSign = rd("PitchSign", 1.0f);
        g_cfg.fovMul = rd("FovMultiplier", 1.0f);
        g_cfg.weatherFadeSec = rd("WeatherFadeSeconds", 30.0f);
    }

    void try_open_map()
    {
        if (g_data != nullptr)
            return;
        const DWORD now = GetTickCount();
        if (now - g_lastOpenTry < 1000)
            return;
        g_lastOpenTry = now;

        g_map = OpenFileMappingA(FILE_MAP_READ, FALSE, kMapName);
        if (g_map == nullptr)
            return;
        g_data = static_cast<const volatile float *>(MapViewOfFile(g_map, FILE_MAP_READ, 0, 0, 64));
        if (g_data == nullptr)
        {
            CloseHandle(g_map);
            g_map = nullptr;
        }
    }

    void resolve(reshade::api::effect_runtime *rt)
    {
        const DWORD now = GetTickCount();
        if (g_h.rt == rt && now - g_h.lastTry < 500)
            return;                                   // don't search every single frame
        g_h.lastTry = now;
        g_h.rt = rt;
        g_h.alive = rt->find_uniform_variable(nullptr, "g_BridgeAlive");
        g_h.pos   = rt->find_uniform_variable(nullptr, "g_CamPos");
        g_h.right = rt->find_uniform_variable(nullptr, "g_CamRight");
        g_h.up    = rt->find_uniform_variable(nullptr, "g_CamUp");
        g_h.fwd   = rt->find_uniform_variable(nullptr, "g_CamFwd");
        g_h.fov   = rt->find_uniform_variable(nullptr, "g_Fov");
        g_h.hour  = rt->find_uniform_variable(nullptr, "g_Hour");
        g_h.wFrom  = rt->find_uniform_variable(nullptr, "g_WeatherFrom");
        g_h.wTo    = rt->find_uniform_variable(nullptr, "g_WeatherTo");
        g_h.wBlend = rt->find_uniform_variable(nullptr, "g_WeatherBlend");
        g_h.ok = g_h.alive.handle != 0 && g_h.pos.handle != 0 && g_h.right.handle != 0 &&
                 g_h.up.handle != 0 && g_h.fwd.handle != 0 && g_h.fov.handle != 0 && g_h.hour.handle != 0;
    }

    void on_reloaded_effects(reshade::api::effect_runtime *)
    {
        g_h.ok = false;
        g_h.rt = nullptr;
    }

    void on_begin_effects(reshade::api::effect_runtime *rt, reshade::api::command_list *,
                          reshade::api::resource_view, reshade::api::resource_view)
    {
        if (!g_h.ok || g_h.rt != rt)
            resolve(rt);
        if (!g_h.ok)
            return;

        try_open_map();

        bool alive = false;
        float pos[3] = {}, right[3] = {}, up[3] = {}, fwd[3] = {};
        float fov = 60.0f, hour = 12.0f;
        float wFrom = 0.0f, wTo = 0.0f, wBlend = 1.0f;

        if (g_data != nullptr && g_data[0] == 1234.0f)
        {
            const float counter = g_data[1];
            const DWORD now = GetTickCount();
            if (counter != g_lastCounter)
            {
                g_lastCounter = counter;
                g_lastChange = now;
            }
            alive = (now - g_lastChange) < 1000;   // script stopped (menu, loading) -> fall back to manual

            if (alive)
            {
                pos[0] = g_data[2]; pos[1] = g_data[3]; pos[2] = g_data[4];
                const float pitchDeg = g_data[5];
                const float headingDeg = g_data[7];
                fov = g_data[8] * g_cfg.fovMul;
                hour = g_data[9];

                // weather: the game only gives the current id, so cross-fade on change ourselves
                const int w = static_cast<int>(g_data[10] + 0.5f);
                if (g_wTo < 0)
                {
                    g_wFrom = g_wTo = w;
                    g_wStart = now;
                }
                else if (w != g_wTo)
                {
                    g_wFrom = g_wTo;
                    g_wTo = w;
                    g_wStart = now;
                }
                const float fadeMs = g_cfg.weatherFadeSec * 1000.0f;
                float k = fadeMs > 1.0f ? static_cast<float>(now - g_wStart) / fadeMs : 1.0f;
                k = k < 0.0f ? 0.0f : (k > 1.0f ? 1.0f : k);
                wFrom = static_cast<float>(g_wFrom);
                wTo = static_cast<float>(g_wTo);
                wBlend = k;

                const float y = (g_cfg.yawSign * headingDeg + g_cfg.yawOffset) * kDeg2Rad;
                const float p = (g_cfg.pitchSign * pitchDeg) * kDeg2Rad;
                const float cy = cosf(y), sy = sinf(y), cp = cosf(p), sp = sinf(p);

                fwd[0] = cp * cy;  fwd[1] = cp * sy;  fwd[2] = sp;
                right[0] = sy;     right[1] = -cy;    right[2] = 0.0f;
                up[0] = -cy * sp;  up[1] = -sy * sp;  up[2] = cp;
            }
        }

        const float aliveF = alive ? 1.0f : 0.0f;
        rt->set_uniform_value_float(g_h.alive, &aliveF, 1);
        if (alive)
        {
            rt->set_uniform_value_float(g_h.pos, pos, 3);
            rt->set_uniform_value_float(g_h.right, right, 3);
            rt->set_uniform_value_float(g_h.up, up, 3);
            rt->set_uniform_value_float(g_h.fwd, fwd, 3);
            rt->set_uniform_value_float(g_h.fov, &fov, 1);
            rt->set_uniform_value_float(g_h.hour, &hour, 1);
            if (g_h.wFrom.handle != 0)  rt->set_uniform_value_float(g_h.wFrom, &wFrom, 1);
            if (g_h.wTo.handle != 0)    rt->set_uniform_value_float(g_h.wTo, &wTo, 1);
            if (g_h.wBlend.handle != 0) rt->set_uniform_value_float(g_h.wBlend, &wBlend, 1);
        }
    }
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID)
{
    switch (fdwReason)
    {
    case DLL_PROCESS_ATTACH:
        if (!reshade::register_addon(hModule))
            return FALSE;
        load_config(hModule);
        reshade::register_event<reshade::addon_event::reshade_begin_effects>(on_begin_effects);
        reshade::register_event<reshade::addon_event::reshade_reloaded_effects>(on_reloaded_effects);
        break;
    case DLL_PROCESS_DETACH:
        reshade::unregister_event<reshade::addon_event::reshade_begin_effects>(on_begin_effects);
        reshade::unregister_event<reshade::addon_event::reshade_reloaded_effects>(on_reloaded_effects);
        reshade::unregister_addon(hModule);
        break;
    }
    return TRUE;
}

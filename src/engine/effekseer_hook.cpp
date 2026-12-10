// Effekseer particle effects, Flamestrike proof (Dec 8, 2026).
//
// Wiring (verified against the vendored 1.80.8 headers and the official
// Examples/OpenGL/main.cpp + DeviceGLFW.cpp):
//   Manager::Create(8000), GL3 graphics device, Renderer::Create(device,
//   8000), SetRestorationOfStatesFlag(true), sprite/ribbon/ring/track/model
//   renderers + texture/model/material/curve loaders, then per frame
//   Update + SetTime/SetProjectionMatrix/SetCameraMatrix +
//   BeginRendering/Draw/EndRendering.
//
// Up-axis fix (CORRECTED from the brief's -90deg): Cube 2 is Z-up, Effekseer
// is Y-up. A rotation about X by +90deg maps Effekseer +Y to Cube +Z.
// Proof against the vendored Matrix43::RotationAxis (row-vector, right-hand
// rule): for axis=(1,0,0), angle=+90deg, Y=(0,1,0) maps to (0,cos,+sin) =
// (0,0,1). The brief's -90deg would map +Y to -Z (upside down). The
// headless screenshot is the arbiter; flip the sign here if the effect
// renders upside down.
//
// Path encoding (CORRECTED from Gemini's draft): Effect::Create takes
// const char16_t* in 1.80.8. Gemini's draft reinterpret_cast a UTF-8
// const char* to const char16_t*, which would feed garbage. The path is
// converted properly below (UTF-8 -> UTF-16).
#include "effekseer_hook.h"

#include "engine.h"

#include <Effekseer.h>
#include <EffekseerRendererGL.h>

#include <string>
#include <unordered_map>
#include <vector>

// nearplane is an FVAR in rendergl.cpp (a plain global, external linkage).
extern float nearplane;

namespace
{
    Effekseer::ManagerRef g_manager;
    EffekseerRendererGL::RendererRef g_renderer;
    bool g_tried = false;      // init attempted (success or permanent failure)
    bool g_available = false;  // init succeeded
    int g_lastmillis = 0;      // last frame time, for the update delta
    std::unordered_map<std::string, Effekseer::EffectRef> g_effects;

    // Proper UTF-8 -> UTF-16 conversion. Effect paths are ASCII in practice,
    // but a reinterpret_cast would be wrong for any non-ASCII byte.
    std::u16string utf8_to_utf16(const char *s)
    {
        std::u16string out;
        if(!s) return out;
        const unsigned char *p = (const unsigned char *)s;
        while(*p)
        {
            char16_t c;
            if(*p < 0x80) { c = *p++; }
            else if((*p & 0xE0) == 0xC0) { c = ((*p & 0x1F) << 6) | (p[1] & 0x3F); p += 2; }
            else if((*p & 0xF0) == 0xE0) { c = ((*p & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); p += 3; }
            else { // 4-byte sequence: encode as a surrogate pair
                uint32_t cp = ((*p & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
                p += 4;
                cp -= 0x10000;
                out.push_back((char16_t)(0xD800 + (cp >> 10)));
                c = (char16_t)(0xDC00 + (cp & 0x3FF));
            }
            out.push_back(c);
        }
        return out;
    }
}

void effekseer_init()
{
    if(g_tried) return;
    g_tried = true;
    // GL3 backend needs GL 3.2+ features (VAOs/shaders). The engine takes a
    // compatibility context and detects the version at runtime (glversion is
    // major*100 + minor*10). Below 3.2, stay unavailable and keep the game
    // working without effects.
    if(glversion < 320)
    {
        conoutf("effekseer: GL version %d < 3.2, effects disabled", glversion);
        return;
    }
    g_manager = Effekseer::Manager::Create(8000);
    if(!g_manager)
    {
        conoutf("effekseer: Manager::Create failed");
        return;
    }
    auto device = EffekseerRendererGL::CreateGraphicsDevice(EffekseerRendererGL::OpenGLDeviceType::OpenGL3);
    g_renderer = EffekseerRendererGL::Renderer::Create(device, 8000);
    if(!g_renderer)
    {
        conoutf("effekseer: Renderer::Create failed");
        g_manager.Reset();
        return;
    }
    // Mandatory: the engine leaves blend/depth/texture/shader state in
    // arbitrary shape after renderparticles, so Effekseer must save/restore
    // GL state around its draw or the rest of the frame corrupts.
    g_renderer->SetRestorationOfStatesFlag(true);

    g_manager->SetSpriteRenderer(g_renderer->CreateSpriteRenderer());
    g_manager->SetRibbonRenderer(g_renderer->CreateRibbonRenderer());
    g_manager->SetRingRenderer(g_renderer->CreateRingRenderer());
    g_manager->SetTrackRenderer(g_renderer->CreateTrackRenderer());
    g_manager->SetModelRenderer(g_renderer->CreateModelRenderer());
    g_manager->SetTextureLoader(g_renderer->CreateTextureLoader());
    g_manager->SetModelLoader(g_renderer->CreateModelLoader());
    g_manager->SetMaterialLoader(g_renderer->CreateMaterialLoader());
    g_manager->SetCurveLoader(Effekseer::MakeRefPtr<Effekseer::CurveLoader>());

    g_available = true;
    g_lastmillis = lastmillis;
    conoutf("effekseer: initialized (GL %d)", glversion);
}

void effekseer_shutdown()
{
    if(g_manager) g_manager->StopAllEffects();
    g_effects.clear();
    g_renderer.Reset();
    g_manager.Reset();
    g_available = false;
    g_tried = false;
}

bool effekseer_available()
{
    return g_available;
}

int effekseer_play_zup(const char *path, float x, float y, float z)
{
    if(!path || !path[0]) return -1;
    effekseer_init();
    if(!g_available) return -1;

    // Resolve the game-relative path (home dir first, then install dir)
    // and load the effect, cached by game path.
    Effekseer::EffectRef effect;
    auto it = g_effects.find(path);
    if(it != g_effects.end()) effect = it->second;
    else
    {
        const char *realpath = findfile(path, "rb");
        if(!realpath)
        {
            conoutf("effekseer: effect not found: %s", path);
            return -1;
        }
        std::u16string u16path = utf8_to_utf16(realpath);
        effect = Effekseer::Effect::Create(g_manager, u16path.c_str());
        if(!effect)
        {
            conoutf("effekseer: Effect::Create failed: %s", path);
            return -1;
        }
        g_effects[path] = effect;
    }

    Effekseer::Handle handle = g_manager->Play(effect, x, y, z);
    if(handle < 0) return -1;
    // Up-axis fix: Cube Z-up, Effekseer Y-up. +90deg about X maps Effekseer
    // +Y to Cube +Z (verified against Matrix43::RotationAxis). The brief's
    // -90deg is wrong (it maps +Y to -Z); flip only if the render proof
    // shows the effect upside down.
    //
    // RENDER-PROOF FINDING (Dec 8): verify passes 1-4 showed no vertical
    // beam with +90deg about X, and the identity probe (passes 5-6) showed
    // no vertical beam either. ROOT CAUSE FOUND: the Texture/ PNGs were
    // Git LFS pointer files (129 bytes), not real images — the shallow
    // clone never fetched LFS objects, so the beam's ribbon texture
    // failed to decode and the beam rendered invisible in EVERY
    // orientation. The white square in verify-1 was the sprite
    // fallback for a null texture. Real PNGs fetched via git lfs pull
    // (git-lfs 3.6.1, ~/workspace/git-lfs/) and copied into
    // packages/effects/magi/Texture/. Re-testing +90deg about X with
    // real textures; the beam (along Effekseer +Y) should now render
    // vertical (Cube +Z).
    g_manager->SetRotation(handle, Effekseer::Vector3D(1.0f, 0.0f, 0.0f), 1.57079632679f);
    return (int)handle;
}

void effekseer_stop(int handle)
{
    if(handle < 0 || !g_manager) return;
    if(g_manager->Exists((Effekseer::Handle)handle)) g_manager->StopEffect((Effekseer::Handle)handle);
}

bool effekseer_is_playing(int handle)
{
    if(handle < 0 || !g_manager) return false;
    return g_manager->Exists((Effekseer::Handle)handle);
}

void effekseer_render_frame(float fovy, float aspect, int farplane)
{
    // Main pass only: the reflection/refraction passes render the world
    // again and must not draw effects (they would double-draw). This hook
    // is only called from gl_drawframe_real, but the guard is cheap.
    if(reflecting || refracting) return;
    effekseer_init();
    if(!g_available || !camera1) return;

    // Update with the real frame delta (clamped so a hitch does not jump
    // effects forward). Update() advances and garbage-collects finished
    // instances automatically.
    float delta = (lastmillis - g_lastmillis) / 16.666f;
    if(delta < 0.0f) delta = 0.0f;
    if(delta > 4.0f) delta = 4.0f;
    g_lastmillis = lastmillis;
    Effekseer::Manager::LayerParameter layer;
    layer.ViewerPosition = Effekseer::Vector3D(camera1->o.x, camera1->o.y, camera1->o.z);
    g_manager->SetLayerParameter(0, layer);
    g_manager->Update(delta);

    // Camera + projection from camera1 (Z-up: up is +Z). Matches the
    // official OpenGL example (PerspectiveFovRH, LookAtRH).
    Effekseer::Vector3D eye(camera1->o.x, camera1->o.y, camera1->o.z);
    vec fwd(camera1->yaw*RAD, camera1->pitch*RAD);
    Effekseer::Vector3D at(eye.X + fwd.x, eye.Y + fwd.y, eye.Z + fwd.z);
    Effekseer::Matrix44 projection;
    projection.PerspectiveFovRH(fovy*RAD, aspect, nearplane, (float)farplane);
    Effekseer::Matrix44 camera;
    camera.LookAtRH(eye, at, Effekseer::Vector3D(0.0f, 0.0f, 1.0f));

    g_renderer->SetTime(totalmillis / 1000.0f);
    g_renderer->SetProjectionMatrix(projection);
    g_renderer->SetCameraMatrix(camera);
    g_renderer->BeginRendering();
    Effekseer::Manager::DrawParameter draw;
    draw.ZNear = 0.0f;
    draw.ZFar = 1.0f;
    draw.ViewProjectionMatrix = g_renderer->GetCameraProjectionMatrix();
    g_manager->Draw(draw);
    g_renderer->EndRendering();
}

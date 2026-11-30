// Original: volition/render_lib/code/rl_scene_renderer_lighting.cpp
//
// The secondary light passes of rl_scene_renderer: each visible light except the primary one draws the terrain and
// the batch of its own visibility pass additively (no shadows), nearest light first.

#include "volition/render_lib/code/rl_scene_renderer.h"

#include "volition/render_lib/code/rl_batched_pass.h"
#include "volition/render_lib/code/rl_camera.h"
#include "volition/render_lib/code/rl_dynamic_lights.h"
#include "volition/render_lib/code/rl_light.h"
#include "volition/render_lib/code/rl_material_library.h"
#include "volition/render_lib/code/rl_renderer.h"
#include "volition/render_lib/code/rl_shadow_system.h"
#include "volition/render_lib/code/rl_terrain_renderer.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "backends/seams.h"
#include "backends/backends.h" // OpenRFG (VOM): the path tracer lights the frame with the lights itself
#include "../../../../external/rfgrt/src/rfgrt/hooks/binding.h" // OpenRFG (VOM): rfgrt_scene_light

// OpenRFG (VOM): the path tracer takes the visible point and spot lights (rfgrt's rfgrt_scene_lights, Lights.PathTraced),
// set by the path tracing backend: while rfgrt_scene_lights_on answers 1, render_lighting_passes hands them over as its
// passes would draw them and draws none (their light soft-shadowed in the GI and the fog, the headlights' beams in it)
void (*Rl_rt_lights_sink)(const rfgrt_scene_light* lights, unsigned int count) = nullptr;
int (*Rl_rt_lights_on)() = nullptr;

void openrfg_log(const char* text); // crash_early.cpp
extern bool g_spotShadowVisEnabled; // rl_scene_shadows.cpp

// The position the lights are sorted by distance to (the camera).
static vector Reference_pos; // 0x01C20A54

extern bool RL_enable_secondary_lights; // 0x014FA46F (rl_scene_renderer.cpp)
extern float g_secondaryLightColorScale; // OpenRFG (rl_renderer.cpp)

// ---- OpenRFG: the Dynamic Lights option (rl_dynamic_lights.h)

int Rl_dynamic_lights_level = 2;
int Rl_dynamic_lights_max = 8;
float Rl_dynamic_lights_distance = 80.0f;

// Per level: the lights drawn at most and how far (meters past a light's range). Every light is one more pass over the
// geometry it reaches, so the count is what costs; a spot light takes two of the 31 visibility passes.
struct Dynamic_lights_preset
{
    int max_lights;
    float distance;
};

static const Dynamic_lights_preset Dynamic_lights_presets[5] = {
    {0, 0.0f}, // off
    {4, 45.0f}, // low
    {8, 80.0f}, // medium
    {14, 130.0f}, // high
    {24, 200.0f}, // very high
};

void rl_dynamic_lights_apply_level(int level)
{
    if (level < 0 || level > 4)
    {
        level = 2;
    }
    Rl_dynamic_lights_level = level;
    Rl_dynamic_lights_max = Dynamic_lights_presets[level].max_lights;
    Rl_dynamic_lights_distance = Dynamic_lights_presets[level].distance;
    RL_enable_secondary_lights = level > 0;
}

int Rl_dynamic_lights_dbg_found = 0;
int Rl_dynamic_lights_dbg_in_range = 0;
int Rl_dynamic_lights_dbg_visible = 0;
int Rl_dynamic_lights_dbg_drawn = 0;
int Rl_dynamic_lights_dbg_headlights = 0;
int Rl_dynamic_lights_dbg_night = 0;
int Rl_dynamic_lights_dbg_fx_updates = 0;
int Rl_dynamic_lights_dbg_fx_light_updates = 0;
int Rl_dynamic_lights_dbg_vehicle_updates = 0;
int Rl_dynamic_lights_dbg_vehicle_lit = 0;
static int Dynamic_lights_dbg_frame = 0;
static char Dynamic_lights_dbg_first[1024] = "";

// OpenRFG: the first four lights drawn (their type, position, colour, attenuation and vis flags), for the report.
void rl_dynamic_lights_debug_light(const rl_light& light, unsigned int vis_flags)
{
    Rl_dynamic_lights_dbg_drawn++;
    if (Rl_dynamic_lights_dbg_drawn <= 4)
    {
        const vector& pos = light.get_position();
        const rl_color_float& color = light.get_color();
        const size_t used = strlen(Dynamic_lights_dbg_first);
        snprintf(Dynamic_lights_dbg_first + used, sizeof(Dynamic_lights_dbg_first) - used, "%s%d: type=%d pos=(%.1f %.1f %.1f) color=(%.2f %.2f %.2f) atten=%.1f..%.1f vis_flags=%08X",
                 used ? " | " : "", Rl_dynamic_lights_dbg_drawn, (int)light.get_light_type(), pos.x, pos.y, pos.z, color.red, color.green, color.blue, light.get_attenuation_start(), light.get_attenuation_end(), vis_flags);
    }
}

// Once every 120 frames, then the counts start over.
unsigned int Rl_dynamic_lights_frame = 0;

void rl_dynamic_lights_debug_report(int scene_lights)
{
    Rl_dynamic_lights_frame++;
    if (++Dynamic_lights_dbg_frame >= 120)
    {
        Dynamic_lights_dbg_frame = 0;
        char text[1600];
        snprintf(text, sizeof(text), "DYNLIGHTS level=%d enabled=%d max=%d dist=%.0f scene_lights=%d found=%d in_range=%d visible=%d drawn=%d headlights=%d night=%d | 2s: fx=%d fx_with_lights=%d vehicle=%d vehicle_lit=%d %s",
                 Rl_dynamic_lights_level, (int)RL_enable_secondary_lights, Rl_dynamic_lights_max, Rl_dynamic_lights_distance, scene_lights, Rl_dynamic_lights_dbg_found,
                 Rl_dynamic_lights_dbg_in_range, Rl_dynamic_lights_dbg_visible, Rl_dynamic_lights_dbg_drawn, Rl_dynamic_lights_dbg_headlights,
                 Rl_dynamic_lights_dbg_night, Rl_dynamic_lights_dbg_fx_updates, Rl_dynamic_lights_dbg_fx_light_updates, Rl_dynamic_lights_dbg_vehicle_updates,
                 Rl_dynamic_lights_dbg_vehicle_lit, Dynamic_lights_dbg_first);
        openrfg_log(text);
        Rl_dynamic_lights_dbg_fx_updates = 0;
        Rl_dynamic_lights_dbg_fx_light_updates = 0;
        Rl_dynamic_lights_dbg_vehicle_updates = 0;
        Rl_dynamic_lights_dbg_vehicle_lit = 0;
    }
    Rl_dynamic_lights_dbg_found = 0;
    Rl_dynamic_lights_dbg_in_range = 0;
    Rl_dynamic_lights_dbg_visible = 0;
    Rl_dynamic_lights_dbg_drawn = 0;
    Dynamic_lights_dbg_first[0] = 0;
}

// The last quarter of the distance fades out.
float rl_dynamic_lights_fade(const rl_light& light, const vector& camera_pos)
{
    if (light.get_light_type() == rl_light::LIGHT_TYPE_DIRECTIONAL || Rl_dynamic_lights_distance <= 0.0f)
    {
        return 1.0f;
    }
    const vector& pos = light.get_position();
    const float dx = pos.x - camera_pos.x;
    const float dy = pos.y - camera_pos.y;
    const float dz = pos.z - camera_pos.z;
    float edge = sqrtf(dx * dx + dy * dy + dz * dz) - light.get_attenuation_end();
    if (edge < 0.0f)
    {
        edge = 0.0f;
    }
    const float fade_range = Rl_dynamic_lights_distance * 0.25f;
    const float fade = (Rl_dynamic_lights_distance - edge) / fade_range;
    return fade < 0.0f ? 0.0f : (fade > 1.0f ? 1.0f : fade);
}

// 0x004C7770 (:9)
bool sort_lights_by_distance(rl_light* const& l1, rl_light* const& l2)
{
    const vector& p1 = l1->get_position();
    const vector& p2 = l2->get_position();
    const float dx1 = p1.x - Reference_pos.x;
    const float dy1 = p1.y - Reference_pos.y;
    const float dz1 = p1.z - Reference_pos.z;
    const float dx2 = p2.x - Reference_pos.x;
    const float dy2 = p2.y - Reference_pos.y;
    const float dz2 = p2.z - Reference_pos.z;
    return dz1 * dz1 + dy1 * dy1 + dx1 * dx1 <= dz2 * dz2 + dy2 * dy2 + dx2 * dx2;
}

// 0x0054DC00 (:19)
// Per light (sorted by distance to the camera): the shadow map cleared to white (when there is one), the light set as
// a secondary light, the additive light pass state (begin_lighting_pass, inlined), the terrain and the batch of the
// light's visibility pass (all passes when it has none), then the macro state back.
// OpenRFG (backends): a seam (backends/seams.h); the path tracer's light shadows and global illumination attach their
// hook here.
OPENRFG_SEAM(Seam_rl_scene_renderer_render_lighting_passes, &rl_scene_renderer::render_lighting_passes, "rl_scene_renderer::render_lighting_passes");
void rl_scene_renderer::render_lighting_passes(rl_renderer& renderer, rl_camera& camera, rl_light& primary_light, rl_batched_pass& batch_to_use, rl_renderable_instance** transparent_casters, unsigned int num_transparent_casters, const bool msaa_enabled)
{
    OPENRFG_SEAM_ENTER(Seam_rl_scene_renderer_render_lighting_passes, this, renderer, camera, primary_light, batch_to_use, transparent_casters, num_transparent_casters, msaa_enabled);
    Reference_pos = camera.get_position();
    m_visible_lights.sort(sort_lights_by_distance);
    // OpenRFG (VOM): the path tracer's lights (Rl_rt_lights_sink): the nearest 32 point and spot lights handed over, with
    // the colour, the attenuation and the hot spot their passes would use (rl_light::fillLightingFragmentShaderData,
    // createHotSpotInfo, the distance fade), and no pass drawn for them (the passes below skip `taken`); any other light
    // keeps its pass
    // Magic numbers: 32 lights (frame_scene.h kMaxTracedLights); a 10 cm source (soft shadows); the 30 cm round the
    // light its lamp's own mesh fills (Lights.Fixture's default).
    const rl_light* taken[32];
    unsigned int n_taken = 0;
    if (Rl_rt_lights_sink != nullptr && Rl_rt_lights_on != nullptr && openrfg_backends_effective_renderer() == OPENRFG_RENDERER_PATH_TRACED &&
        Rl_rt_lights_on() != 0)
    {
        rfgrt_scene_light traced[32];
        unsigned int n = 0;
        for (int i = 0; i < m_visible_lights.size() && n < 32; i++)
        {
            const rl_light* light = m_visible_lights[i];
            if (light == &primary_light)
            {
                continue;
            }
            const rl_light::light_type type = light->get_light_type();
            if (type != rl_light::LIGHT_TYPE_POINT && type != rl_light::LIGHT_TYPE_SPOT_LIGHT)
            {
                continue;
            }
            const float fade = rl_dynamic_lights_fade(*light, Reference_pos);
            if (fade <= 0.0f)
            {
                continue;
            }
            taken[n_taken++] = light;
            rfgrt_scene_light& out = traced[n++];
            const vector& pos = light->get_position();
            const rl_color_float& color = light->get_color();
            out.position[0] = pos.x;
            out.position[1] = pos.y;
            out.position[2] = pos.z;
            out.range = light->get_attenuation_end();
            out.range_start = light->get_attenuation_start();
            out.color[0] = color.red * fade;
            out.color[1] = color.green * fade;
            out.color[2] = color.blue * fade;
            out.direction[0] = out.direction[1] = out.direction[2] = 0.0f;
            out.cos_hotspot = out.cos_falloff = -2.0f;
            if (type == rl_light::LIGHT_TYPE_SPOT_LIGHT)
            {
                const vector& fvec = light->get_rotation().fvec;
                out.direction[0] = fvec.x;
                out.direction[1] = fvec.y;
                out.direction[2] = fvec.z;
                const float cos_hotspot = cosf(light->get_hotspot_size());
                float cos_falloff = cosf(light->get_hotspot_falloff_size());
                if (cos_hotspot <= cos_falloff)
                {
                    cos_falloff = cos_hotspot - 1e-05f;
                }
                out.cos_hotspot = cos_hotspot;
                out.cos_falloff = cos_falloff;
            }
            out.source_radius = 0.1f;
            out.fixture = 0.3f;
            out.type = (unsigned int)type;
        }
        Rl_rt_lights_sink(traced, n);
    }
    // OpenRFG: stage 1 of the dynamic light shadows, the nearest spot light's shadow map (the Ctrl+Shift+K debug view).
    if (g_spotShadowVisEnabled)
    {
        static unsigned int s_logged = 0;
        for (int i = 0; i < m_visible_lights.size(); i++)
        {
            rl_light* spot = m_visible_lights[i];
            if (spot != &primary_light && render_spot_light_shadow_map(renderer, camera, *spot, batch_to_use, transparent_casters, num_transparent_casters))
            {
                if (s_logged++ % 240 == 0)
                {
                    char text[200];
                    snprintf(text, sizeof(text), "DYNLIGHTS spot shadow map drawn for light at (%.1f %.1f %.1f) range=%.1f", spot->get_position().x, spot->get_position().y, spot->get_position().z, spot->get_attenuation_end());
                    openrfg_log(text);
                }
                break;
            }
        }
    }
    for (int i = 0; i < m_visible_lights.size(); i++)
    {
        rl_light* light = m_visible_lights[i];
        if (light == &primary_light)
        {
            continue;
        }
        // OpenRFG (VOM): a light the path tracer lights the frame with has no pass
        bool is_taken = false;
        for (unsigned int t = 0; t < n_taken && !is_taken; t++)
        {
            is_taken = taken[t] == light;
        }
        if (is_taken)
        {
            continue;
        }
        // OpenRFG: the Dynamic Lights distance fade (the visibility manager already dropped the lights past it).
        const float fade = rl_dynamic_lights_fade(*light, Reference_pos);
        if (fade <= 0.0f)
        {
            continue;
        }
        g_secondaryLightColorScale = fade;
        rl_shadow_render_parameters shadow_params;
        const rl_dev_render_target& shadow_rt = m_shadow_map_target.get_dev_render_target();
        if (shadow_rt.pData != nullptr)
        {
            const rl_dev_depth_stencil_target no_ds;
            renderer.begin_pass(m_shadow_map_target.get_dev_render_target(), no_ds);
            // Magic number: clear flags 1, color.
            renderer.clear(rl_color_float(1.0f, 1.0f, 1.0f, 1.0f), 1, 1.0f, 0);
            renderer.end_pass();
        }
        unsigned int vis_flags = 0xFFFFFFFF;
        if (light->m_vis_pass_index != 0xFFFF)
        {
            vis_flags = 1u << (light->m_vis_pass_index & 0x1F);
        }
        rl_iterrain_renderer* terrain_renderer_p = m_terrain_renderer_p;
        const rl_primitive_state saved_state = renderer.get_macro_state();
        renderer.set_active_camera(&camera);
        renderer.set_is_base_pass(false);
        renderer.set_light(*light, false);
        rl_dynamic_lights_debug_light(*light, vis_flags); // OpenRFG diagnostics
        // Magic numbers: the packed light pass state (additive alpha, read depth, back face culling, RGBA writes and
        // msaa bit 19).
        rl_primitive_state light_state;
        light_state.set_bits((unsigned int)msaa_enabled << 19 | 0x2A081);
        renderer.set_macro_state(light_state, false);
        set_shadow_states(shadow_params, renderer);
        renderer.set_world_transform(IDENTITY_MATRIX43);
        camera.render_refresh(renderer);
        renderer.set_shadow_texture_transform(shadow_params.shadow_texture_matrix);
        if (terrain_renderer_p != nullptr)
        {
            terrain_renderer_p->render_lighting_pass(renderer, camera, light, vis_flags, false);
        }
        batch_to_use.render(renderer, camera, vis_flags, false);
        batch_to_use.render_decals(renderer);
        rl_material_library_clear_render_material(renderer);
        camera.render_refresh(renderer);
        renderer.set_macro_state(saved_state, false);
    }
    g_secondaryLightColorScale = 1.0f; // OpenRFG
}

// 0x00545C00 (:56)
// One light pass: the terrain and the batch of the passes (and its decals unless skip_decals).
void rl_scene_renderer::render_lighting_pass(rl_renderer& renderer, rl_camera& camera, rl_light& light, rl_shadow_render_parameters& shadow_render_params, rl_iterrain_renderer* terrain_renderer_p, rl_batched_pass& batched_pass, const unsigned int vis_flags, const bool skip_decals, const bool alpha_blend, const rl_prim_color_write_mode color_write_mode, const bool msaa_enabled)
{
    const rl_primitive_state saved_state = renderer.get_macro_state();
    begin_lighting_pass(renderer, camera, light, shadow_render_params, alpha_blend, color_write_mode, msaa_enabled);
    if (terrain_renderer_p != nullptr)
    {
        terrain_renderer_p->render_lighting_pass(renderer, camera, &light, vis_flags, skip_decals);
    }
    batched_pass.render(renderer, camera, vis_flags, skip_decals);
    if (!skip_decals)
    {
        batched_pass.render_decals(renderer);
    }
    rl_material_library_clear_render_material(renderer);
    camera.render_refresh(renderer);
    renderer.set_macro_state(saved_state, false);
}

// 0x0052E6E0 (:76)
// The light as a secondary light and the additive light pass state (alpha mode 1 or 2 with alpha_blend, read depth,
// back face culling), the shadow states and the shadow texture transform.
void rl_scene_renderer::begin_lighting_pass(rl_renderer& renderer, rl_camera& camera, rl_light& light, rl_shadow_render_parameters& shadow_render_params, const bool alpha_blend, const rl_prim_color_write_mode color_write_mode, const bool msaa_enabled)
{
    renderer.set_active_camera(&camera);
    renderer.set_is_base_pass(false);
    renderer.set_light(light, false);
    // Magic numbers: the packed state (color write bits 15-17, msaa bit 19, alpha mode alpha_blend + 1, read depth
    // 0x80, back face culling 0x2000).
    rl_primitive_state state;
    state.set_bits(((unsigned int)msaa_enabled << 4 | ((unsigned int)color_write_mode & RLPCW_GA)) << 15 | ((unsigned int)alpha_blend + 1) | 0x2080);
    renderer.set_macro_state(state, false);
    set_shadow_states(shadow_render_params, renderer);
    renderer.set_world_transform(IDENTITY_MATRIX43);
    camera.render_refresh(renderer);
    renderer.set_shadow_texture_transform(shadow_render_params.shadow_texture_matrix);
}

// 0x0052E790 (:103)
void rl_scene_renderer::end_lighting_pass(rl_camera& camera, rl_renderer& renderer)
{
    rl_material_library_clear_render_material(renderer);
    camera.render_refresh(renderer);
}

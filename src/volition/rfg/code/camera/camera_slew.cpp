// Original: volition/rfg/code/camera/camera_slew.cpp
//
// The slew camera mode (stub_impl.md S5): a debug camera its controls move (control_debug_slew); the mode only sets
// the fov. Compiled in rfg_camera_unity.cpp.

#include "volition/rfg/code/camera/camera_slew.h"

#include "volition/rfg/code/camera/rfg_camera.h"
#include "volition/rfg/code/gamewide/game_trace.h"

#include <math.h>

static float Camera_slew_fov = 45.0f; // 0x016488D8

// 0x006C7040 (:80)
void camera_slew_mode_init()
{
    Rfg_camera.ideal_fov = Camera_slew_fov;
}

// 0x006C7060 (:90)
void camera_slew_set_fov(float fov_deg)
{
    Camera_slew_fov = fov_deg;
    if (Rfg_camera.mode == CAMERA_SLEW_MODE || Camera_third_person_lock)
    {
        Rfg_camera.ideal_fov = fov_deg;
    }
}

// 0x006C7090 (:99)
// Empty in rfg.exe: the slew controls move the camera directly.
extern "C" __declspec(dllimport) short __stdcall GetAsyncKeyState(int vKey);

extern int Mouse_dx;
extern int Mouse_dy;

bool debug_menu_is_open(); // debug_menu.cpp

// OpenRFG: a camera orientation with no roll: heading yaw (radians about the world's up, 0 = +z) and pitch (radians,
// + = up).
static void camera_slew_make_orient(matrix& m, float yaw, float pitch)
{
    const float cp = cosf(pitch);
    m.fvec = vector(sinf(yaw) * cp, sinf(pitch), cosf(yaw) * cp);
    m.rvec = vector(cosf(yaw), 0.0f, -sinf(yaw));
    m.uvec = vector(m.fvec.y * m.rvec.z - m.fvec.z * m.rvec.y, m.fvec.z * m.rvec.x - m.fvec.x * m.rvec.z, m.fvec.x * m.rvec.y - m.fvec.y * m.rvec.x);
}

// OpenRFG debug free camera (the debug menu's FREE CAMERA row; it was F10): mouse = look, WASD = move/strafe,
// E/PageUp and Q/PageDown = up/down, Shift = 5x faster. Held still while the debug menu is open (it has the keyboard).
void camera_slew_process(float step_time, bool last_step_of_frame)
{
    if (debug_menu_is_open())
    {
        return;
    }
    #define SLEWK(vk) ((GetAsyncKeyState(vk) & 0x8000) != 0)
    const float speed = SLEWK(0x10) ? 100.0f : 20.0f; // m/s
    const float d = speed * step_time;
    const float sens = 0.003f; // rad per mouse pixel
    // Yaw about the world's up and pitch about the camera's right, rebuilt with no roll each step (turning about the
    // camera's own up while it looked up or down tilted it, and the tilt added up). The turns go through the matrix's
    // own rotations so their directions are the original's.
    {
        const vector f0 = Rfg_camera.ideal_orient.fvec;
        const float len = sqrtf(f0.x * f0.x + f0.y * f0.y + f0.z * f0.z);
        float fy = len > 0.0f ? f0.y / len : 0.0f;
        fy = fy > 1.0f ? 1.0f : (fy < -1.0f ? -1.0f : fy);
        float pitch = asinf(fy);
        float yaw = (f0.x == 0.0f && f0.z == 0.0f) ? 0.0f : atan2f(f0.x, f0.z);
        matrix m;
        camera_slew_make_orient(m, yaw, 0.0f); // level: its up is the world's
        m.rotate_around_local_y((float)Mouse_dx * sens);
        yaw = atan2f(m.fvec.x, m.fvec.z);
        camera_slew_make_orient(m, yaw, pitch);
        m.rotate_around_local_x((float)Mouse_dy * sens);
        fy = m.fvec.y > 1.0f ? 1.0f : (m.fvec.y < -1.0f ? -1.0f : m.fvec.y);
        pitch = asinf(fy);
        // Magic number: 1.5 rad (86 degrees) up or down at most, short of straight up where the heading is lost.
        pitch = pitch > 1.5f ? 1.5f : (pitch < -1.5f ? -1.5f : pitch);
        camera_slew_make_orient(Rfg_camera.ideal_orient, yaw, pitch);
    }
    const vector f = Rfg_camera.ideal_orient.fvec;
    const vector r = Rfg_camera.ideal_orient.rvec;
    float mx = 0.0f, my = 0.0f, mz = 0.0f;
    if (SLEWK(0x57)) { mx += f.x * d; my += f.y * d; mz += f.z * d; } // W
    if (SLEWK(0x53)) { mx -= f.x * d; my -= f.y * d; mz -= f.z * d; } // S
    if (SLEWK(0x44)) { mx += r.x * d; my += r.y * d; mz += r.z * d; } // D
    if (SLEWK(0x41)) { mx -= r.x * d; my -= r.y * d; mz -= r.z * d; } // A
    if (SLEWK(0x21) || SLEWK(0x45)) my += d; // E or page up
    if (SLEWK(0x22) || SLEWK(0x51)) my -= d; // Q or page down
    #undef SLEWK
    Rfg_camera.ideal_pos.x += mx;
    Rfg_camera.ideal_pos.y += my;
    Rfg_camera.ideal_pos.z += mz;
    // No smoothing lag: the smoothing step blends from last_* to ideal_*.
    Rfg_camera.last_pos = Rfg_camera.ideal_pos;
    Rfg_camera.last_orient = Rfg_camera.ideal_orient;
    Rfg_camera.real_pos = Rfg_camera.ideal_pos;
    Rfg_camera.real_orient = Rfg_camera.ideal_orient;
    { static int n = 0; if ((n++ % 120) == 0) { GAME_TRACE("debug", "slew pos=(%.1f %.1f %.1f) mouse=%d,%d", Rfg_camera.ideal_pos.x, Rfg_camera.ideal_pos.y, Rfg_camera.ideal_pos.z, Mouse_dx, Mouse_dy); } }
}

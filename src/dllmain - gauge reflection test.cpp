// ClodVrOverlayProbe — gauge reflection test build (Option A: UpdateSubresource).
//
// Strategy:
//   * Identify the gauge fisheye texture at CreateTexture2D time (device vtable
//     hook — safe because device vtable is shared module memory).
//   * Decode the BC3_UNORM_SRGB initial data to RGBA8 once when detected; this
//     is our remap source.
//   * Every frame, from inside the ClearRenderTargetView hook (already proven
//     safe with inline patching), compute an HMD-driven UV remap of the source
//     RGBA, encode to BC3, and UpdateSubresource the gauge texture in place.
//   * The game's existing pixel shader (15343) then samples the modified
//     texture — atmospherics, shadows, lighting all kept intact.
//
// Why not substitute the SRV binding instead: PSSetShaderResources' MSVC x64
// prologue has stack-relative writes that the trampoline's RSP shift corrupts.
// Hooking it would require either MinHook or a naked-asm hook with JMP
// semantics. The UpdateSubresource path avoids that entirely.

#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include "openvr.h"

#include <array>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace {

// ---------------------------------------------------------------------------
// Constants / globals
// ---------------------------------------------------------------------------

constexpr UINT kEyeWidth = 2688;
constexpr UINT kEyeHeight = 2880;
constexpr UINT kGaugeSize = 256;
constexpr size_t kRgbaBytes = kGaugeSize * kGaugeSize * 4;
constexpr size_t kBc3Bytes  = (kGaugeSize / 4) * (kGaugeSize / 4) * 16; // 64 KB

FILE* g_log = nullptr;
std::mutex g_log_mutex;
HMODULE g_module = nullptr;
std::string g_config_path;

struct ProbeConfig {
    bool gauge_reflection_enabled = true;
    float zoom = 1.8f;
    float pan_per_radian = 0.18f;
    float pos_sensitivity = 0.5f;    // UV units per metre of HMD position delta
    UINT  update_rate_hz = 45;       // throttle UpdateSubresource cadence
    float pose_smoothing = 0.6f;     // 0 = no smoothing (raw input). 0.6 ~ comfortable
    bool rot_invert_u = false;       // flip yaw → U sign
    bool rot_invert_v = false;       // flip pitch → V sign
    bool pos_invert_u = false;       // flip dx → U sign
    bool pos_invert_v = false;       // flip dy → V sign
    bool log_diagnostics = false;
    bool ignore_signature = false; // if true, capture the first valid 256x256 BC3_SRGB regardless of alpha pattern
    bool verbose_create_log = true; // dump every CreateTexture2D call for diagnostic
};

ProbeConfig g_config{};
std::mutex g_config_mutex;
ULONGLONG g_last_config_reload_ms = 0;

void log_line(const char* fmt, ...) {
    std::lock_guard lock(g_log_mutex);
    if (!g_log) return;
    va_list args;
    va_start(args, fmt);
    vfprintf(g_log, fmt, args);
    va_end(args);
    fputc('\n', g_log);
    fflush(g_log);
}

std::string directory_of_path(const std::string& path) {
    const size_t pos = path.find_last_of("\\/");
    if (pos == std::string::npos) return {};
    return path.substr(0, pos);
}

bool ends_with_case_insensitive(const std::string& value, const char* suffix) {
    const size_t suffix_len = strlen(suffix);
    if (value.size() < suffix_len) return false;
    const size_t offset = value.size() - suffix_len;
    for (size_t i = 0; i < suffix_len; ++i) {
        const char a = static_cast<char>(tolower(static_cast<unsigned char>(value[offset + i])));
        const char b = static_cast<char>(tolower(static_cast<unsigned char>(suffix[i])));
        if (a != b) return false;
    }
    return true;
}

std::string default_config_path() {
    char module_path[MAX_PATH]{};
    if (!GetModuleFileNameA(g_module, module_path, MAX_PATH)) return "ClodVrOverlayProbe.ini";
    std::string dir = directory_of_path(module_path);
    if (ends_with_case_insensitive(dir, "\\build") || ends_with_case_insensitive(dir, "/build")) {
        dir = directory_of_path(dir);
    }
    return dir + "\\ClodVrOverlayProbe.ini";
}

float read_ini_float(const char* section, const char* key, float fallback) {
    char buffer[64]{};
    char fallback_text[64]{};
    snprintf(fallback_text, sizeof(fallback_text), "%.6f", fallback);
    GetPrivateProfileStringA(section, key, fallback_text, buffer, static_cast<DWORD>(sizeof(buffer)), g_config_path.c_str());
    char* end = nullptr;
    const float value = strtof(buffer, &end);
    return (end != buffer) ? value : fallback;
}

bool read_ini_bool(const char* section, const char* key, bool fallback) {
    char buffer[32]{};
    GetPrivateProfileStringA(section, key, fallback ? "1" : "0", buffer, static_cast<DWORD>(sizeof(buffer)), g_config_path.c_str());
    return atoi(buffer) != 0;
}

void reload_config_if_needed(bool force = false) {
    const ULONGLONG now = GetTickCount64();
    if (!force && (now - g_last_config_reload_ms) < 1000) return;
    g_last_config_reload_ms = now;

    ProbeConfig next{};
    next.gauge_reflection_enabled = read_ini_bool("gauge_reflection", "enabled", next.gauge_reflection_enabled);
    next.zoom = std::max(0.1f, read_ini_float("gauge_reflection", "zoom", next.zoom));
    next.pan_per_radian = read_ini_float("gauge_reflection", "pan_per_radian", next.pan_per_radian);
    next.log_diagnostics = read_ini_bool("gauge_reflection", "log_diagnostics", next.log_diagnostics);
    next.ignore_signature = read_ini_bool("gauge_reflection", "ignore_signature", next.ignore_signature);
    next.verbose_create_log = read_ini_bool("gauge_reflection", "verbose_create_log", next.verbose_create_log);
    next.pos_sensitivity = read_ini_float("gauge_reflection", "pos_sensitivity", next.pos_sensitivity);
    next.pose_smoothing = std::max(0.0f, std::min(0.99f, read_ini_float("gauge_reflection", "pose_smoothing", next.pose_smoothing)));
    next.rot_invert_u = read_ini_bool("gauge_reflection", "rot_invert_u", next.rot_invert_u);
    next.rot_invert_v = read_ini_bool("gauge_reflection", "rot_invert_v", next.rot_invert_v);
    next.pos_invert_u = read_ini_bool("gauge_reflection", "pos_invert_u", next.pos_invert_u);
    next.pos_invert_v = read_ini_bool("gauge_reflection", "pos_invert_v", next.pos_invert_v);
    {
        char buf[32]{};
        char fallback[32]{};
        snprintf(fallback, sizeof(fallback), "%u", next.update_rate_hz);
        GetPrivateProfileStringA("gauge_reflection", "update_rate_hz", fallback, buf, sizeof(buf), g_config_path.c_str());
        const int v = atoi(buf);
        next.update_rate_hz = (v > 0) ? static_cast<UINT>(v) : next.update_rate_hz;
    }

    {
        std::lock_guard lock(g_config_mutex);
        g_config = next;
    }

    if (force) {
        log_line("Config loaded from %s: gauge_reflection.enabled=%d zoom=%.3f pan_per_radian=%.4f log=%d ignore_signature=%d verbose=%d",
                 g_config_path.c_str(),
                 next.gauge_reflection_enabled ? 1 : 0,
                 next.zoom,
                 next.pan_per_radian,
                 next.log_diagnostics ? 1 : 0,
                 next.ignore_signature ? 1 : 0,
                 next.verbose_create_log ? 1 : 0);
    }
}

ProbeConfig current_config() {
    reload_config_if_needed(false);
    std::lock_guard lock(g_config_mutex);
    return g_config;
}

// ---------------------------------------------------------------------------
// Hook infrastructure
// ---------------------------------------------------------------------------

struct InlineHook {
    void* target = nullptr;
    std::array<std::uint8_t, 16> original{};
    void* trampoline = nullptr;
    size_t patch_size = 12;
};

struct VTableHook {
    void** slot = nullptr;
    void* original = nullptr;
};

bool install_inline_hook(void* target, void* replacement, InlineHook& hook,
                         void** real_out = nullptr) {
    if (!target || !replacement) return false;

    hook.target = target;
    memcpy(hook.original.data(), target, hook.patch_size);

    constexpr size_t trampoline_size = 64;
    hook.trampoline = VirtualAlloc(nullptr, trampoline_size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!hook.trampoline) return false;

    auto* tramp = static_cast<std::uint8_t*>(hook.trampoline);
    memcpy(tramp, hook.original.data(), hook.patch_size);
    tramp[hook.patch_size + 0] = 0x48;
    tramp[hook.patch_size + 1] = 0xB8;
    *reinterpret_cast<void**>(tramp + hook.patch_size + 2) =
        static_cast<std::uint8_t*>(target) + hook.patch_size;
    tramp[hook.patch_size + 10] = 0xFF;
    tramp[hook.patch_size + 11] = 0xE0;

    if (real_out) *real_out = hook.trampoline;
    _ReadWriteBarrier();

    DWORD old_protect = 0;
    if (!VirtualProtect(target, hook.patch_size, PAGE_EXECUTE_READWRITE, &old_protect)) return false;

    auto* patch = static_cast<std::uint8_t*>(target);
    patch[0] = 0x48;
    patch[1] = 0xB8;
    *reinterpret_cast<void**>(patch + 2) = replacement;
    patch[10] = 0xFF;
    patch[11] = 0xE0;

    FlushInstructionCache(GetCurrentProcess(), target, hook.patch_size);
    VirtualProtect(target, hook.patch_size, old_protect, &old_protect);
    return true;
}

bool remove_inline_hook(InlineHook& hook) {
    if (!hook.target) return true;
    DWORD old_protect = 0;
    if (!VirtualProtect(hook.target, hook.patch_size, PAGE_EXECUTE_READWRITE, &old_protect)) return false;
    memcpy(hook.target, hook.original.data(), hook.patch_size);
    FlushInstructionCache(GetCurrentProcess(), hook.target, hook.patch_size);
    VirtualProtect(hook.target, hook.patch_size, old_protect, &old_protect);
    if (hook.trampoline) {
        VirtualFree(hook.trampoline, 0, MEM_RELEASE);
        hook.trampoline = nullptr;
    }
    hook.target = nullptr;
    return true;
}

bool install_vtable_hook(void** slot, void* replacement, VTableHook& hook,
                         void** real_out = nullptr) {
    if (!slot || !replacement) return false;
    DWORD old_protect = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_protect)) return false;

    hook.slot = slot;
    hook.original = *slot;
    if (real_out) *real_out = hook.original;
    _ReadWriteBarrier();
    *slot = replacement;

    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    VirtualProtect(slot, sizeof(void*), old_protect, &old_protect);
    return true;
}

bool remove_vtable_hook(VTableHook& hook) {
    if (!hook.slot) return true;
    DWORD old_protect = 0;
    if (!VirtualProtect(hook.slot, sizeof(void*), PAGE_READWRITE, &old_protect)) return false;
    *hook.slot = hook.original;
    FlushInstructionCache(GetCurrentProcess(), hook.slot, sizeof(void*));
    VirtualProtect(hook.slot, sizeof(void*), old_protect, &old_protect);
    hook.slot = nullptr;
    hook.original = nullptr;
    return true;
}

// ---------------------------------------------------------------------------
// D3D11 hook state
// ---------------------------------------------------------------------------

using CreateTexture2DFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
using ClearRenderTargetViewFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT[4]);

VTableHook g_create_tex_hook;
InlineHook g_clear_rtv_hook;
CreateTexture2DFn       real_create_texture_2d = nullptr;
ClearRenderTargetViewFn real_clear_render_target_view = nullptr;

// ---------------------------------------------------------------------------
// Gauge state
// ---------------------------------------------------------------------------

std::mutex g_gauge_mutex;
std::atomic<ID3D11Texture2D*> g_gauge_texture{nullptr}; // the confirmed gauge fisheye texture
std::vector<std::uint8_t> g_source_rgba;                // 256x256 RGBA8 — decoded from confirmed candidate's mip 0
std::vector<std::uint8_t> g_remap_rgba;                 // per-frame remap output (256x256 RGBA8)
std::vector<std::uint8_t> g_bc3_buffer;                 // per-frame encoded BC3 (64 KB)
std::atomic_bool g_source_ready{false};
std::atomic_uint g_update_count{0};
std::atomic_uint g_clear_count{0};
std::atomic_bool g_unloading{false};

// Candidate tracking. The game creates 256x256 BC3_UNORM_SRGB DEFAULT textures
// WITHOUT pInitialData (content uploaded later via staging copies). We collect
// every such candidate at create time and later use staging-readback to
// identify the actual gauge texture by content signature.
struct GaugeCandidate {
    ID3D11Texture2D* tex = nullptr;
    UINT mip_levels = 1;
    UINT check_attempts = 0;
};
std::mutex g_candidates_mutex;
std::vector<GaugeCandidate> g_candidates;
constexpr size_t kMaxCandidates = 256;
std::atomic_uint g_next_check_index{0};
std::atomic_uint g_check_attempt_count{0};
std::atomic_uint g_signature_fail_count{0};

// Throttle timestamps (millisecond precision). Atomic to handle concurrent
// fires from the game's render thread(s).
std::atomic<ULONGLONG> g_last_update_ms{0};
std::atomic<ULONGLONG> g_last_identify_ms{0};

// Smoothed pose state — exponential moving average applied before UV transform.
// Protected by g_gauge_mutex (only used in update_gauge_texture).
float g_smooth_yaw = 0.0f;
float g_smooth_pitch = 0.0f;
float g_smooth_dx = 0.0f;
float g_smooth_dy = 0.0f;
float g_smooth_dz = 0.0f;
bool  g_smooth_initialized = false;

// Original BC3 mip-0 data captured when the gauge is first identified,
// so we can restore the texture to its original state on unload.
std::vector<std::uint8_t> g_original_bc3;

HANDLE g_singleton_mutex = nullptr;
bool g_owns_singleton = false;

// ---------------------------------------------------------------------------
// OpenVR
// ---------------------------------------------------------------------------

using VRGetGenericInterfaceFn = void*(VR_CALLTYPE*)(const char*, vr::EVRInitError*);
VRGetGenericInterfaceFn g_vr_get_generic_interface = nullptr;
vr::IVRSystem* g_vr_system = nullptr;
std::atomic_bool g_openvr_logged{false};

vr::IVRSystem* get_vr_system() {
    if (g_vr_system) return g_vr_system;
    HMODULE openvr = GetModuleHandleW(L"openvr_api.dll");
    if (!openvr) openvr = LoadLibraryW(L"openvr_api.dll");
    if (!openvr) {
        if (!g_openvr_logged.exchange(true)) log_line("openvr_api.dll not loaded/found");
        return nullptr;
    }
    g_vr_get_generic_interface = reinterpret_cast<VRGetGenericInterfaceFn>(GetProcAddress(openvr, "VR_GetGenericInterface"));
    if (!g_vr_get_generic_interface) {
        if (!g_openvr_logged.exchange(true)) log_line("VR_GetGenericInterface not found");
        return nullptr;
    }
    const char* versions[] = {
        vr::IVRSystem_Version, "IVRSystem_025", "IVRSystem_024", "IVRSystem_023",
        "IVRSystem_022", "IVRSystem_021", "IVRSystem_020", "IVRSystem_019",
    };
    for (const char* v : versions) {
        vr::EVRInitError err = vr::VRInitError_None;
        void* iface = g_vr_get_generic_interface(v, &err);
        if (iface && err == vr::VRInitError_None) {
            g_vr_system = static_cast<vr::IVRSystem*>(iface);
            log_line("OpenVR IVRSystem acquired: %s", v);
            return g_vr_system;
        }
    }
    if (!g_openvr_logged.exchange(true)) log_line("Could not acquire IVRSystem");
    return nullptr;
}

struct HmdPose {
    float pitch_rad = 0.0f;
    float yaw_rad = 0.0f;
    float dx = 0.0f; // metres, tracking-space delta from initial-seen pose
    float dy = 0.0f;
    float dz = 0.0f;
};

// Neutral position captured the first time we see a valid HMD pose. Subsequent
// queries return tx/ty/tz relative to it, so the user's initial seated head
// position counts as "zero".
std::atomic_bool g_neutral_pose_set{false};
float g_neutral_pos[3] = {0.0f, 0.0f, 0.0f};

bool query_hmd_pose(HmdPose& out) {
    vr::IVRSystem* sys = get_vr_system();
    if (!sys) return false;

    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount]{};
    sys->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0.0f, poses, vr::k_unMaxTrackedDeviceCount);
    const auto& hmd = poses[vr::k_unTrackedDeviceIndex_Hmd];
    if (!hmd.bPoseIsValid) return false;

    const float r12 = hmd.mDeviceToAbsoluteTracking.m[1][2];
    const float r02 = hmd.mDeviceToAbsoluteTracking.m[0][2];
    const float r22 = hmd.mDeviceToAbsoluteTracking.m[2][2];
    const float clamped = std::max(-1.0f, std::min(1.0f, -r12));
    out.pitch_rad = std::asin(clamped);
    out.yaw_rad = std::atan2(r02, r22);

    const float tx = hmd.mDeviceToAbsoluteTracking.m[0][3];
    const float ty = hmd.mDeviceToAbsoluteTracking.m[1][3];
    const float tz = hmd.mDeviceToAbsoluteTracking.m[2][3];
    if (!g_neutral_pose_set.load()) {
        g_neutral_pos[0] = tx;
        g_neutral_pos[1] = ty;
        g_neutral_pos[2] = tz;
        g_neutral_pose_set.store(true);
    }
    out.dx = tx - g_neutral_pos[0];
    out.dy = ty - g_neutral_pos[1];
    out.dz = tz - g_neutral_pos[2];
    return true;
}

// ---------------------------------------------------------------------------
// BC3 codec (minimal, single-file). BC3 = 16-byte block per 4x4 pixels.
//   bytes 0-7:  alpha block (2 endpoint bytes + 48 bits of 3-bit indices)
//   bytes 8-15: color block (DXT1 4-color, 2 RGB565 endpoints + 32 bits of 2-bit indices)
// ---------------------------------------------------------------------------

inline std::uint16_t rgb_to_565(int r, int g, int b) {
    r = std::min(255, std::max(0, r));
    g = std::min(255, std::max(0, g));
    b = std::min(255, std::max(0, b));
    return static_cast<std::uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

inline void rgb_from_565(std::uint16_t v, int& r, int& g, int& b) {
    const int r5 = (v >> 11) & 0x1F;
    const int g6 = (v >> 5)  & 0x3F;
    const int b5 =  v        & 0x1F;
    r = (r5 << 3) | (r5 >> 2);
    g = (g6 << 2) | (g6 >> 4);
    b = (b5 << 3) | (b5 >> 2);
}

// --- Decode one BC3 block into 16 RGBA pixels written at (out_rgba + row*out_stride + col*4)
void decode_bc3_block(const std::uint8_t* block, std::uint8_t* out_rgba, size_t out_stride) {
    // Alpha block (bytes 0..7)
    const int a0 = block[0];
    const int a1 = block[1];
    int alpha[8];
    alpha[0] = a0;
    alpha[1] = a1;
    if (a0 > a1) {
        for (int i = 1; i < 7; ++i) alpha[i + 1] = ((7 - i) * a0 + i * a1) / 7;
    } else {
        for (int i = 1; i < 5; ++i) alpha[i + 1] = ((5 - i) * a0 + i * a1) / 5;
        alpha[6] = 0;
        alpha[7] = 255;
    }

    // 48-bit index bitfield
    std::uint64_t alpha_bits = 0;
    for (int i = 0; i < 6; ++i) alpha_bits |= static_cast<std::uint64_t>(block[2 + i]) << (i * 8);

    // Color block (bytes 8..15)
    const std::uint16_t c0_565 = static_cast<std::uint16_t>(block[8] | (block[9] << 8));
    const std::uint16_t c1_565 = static_cast<std::uint16_t>(block[10] | (block[11] << 8));
    int rgb[4][3];
    rgb_from_565(c0_565, rgb[0][0], rgb[0][1], rgb[0][2]);
    rgb_from_565(c1_565, rgb[1][0], rgb[1][1], rgb[1][2]);
    // BC3 always uses the 4-color mode regardless of c0 vs c1 ordering
    for (int k = 0; k < 3; ++k) {
        rgb[2][k] = (2 * rgb[0][k] + rgb[1][k]) / 3;
        rgb[3][k] = (rgb[0][k] + 2 * rgb[1][k]) / 3;
    }
    const std::uint32_t color_bits =
        static_cast<std::uint32_t>(block[12]) |
        (static_cast<std::uint32_t>(block[13]) << 8) |
        (static_cast<std::uint32_t>(block[14]) << 16) |
        (static_cast<std::uint32_t>(block[15]) << 24);

    for (int py = 0; py < 4; ++py) {
        std::uint8_t* row = out_rgba + py * out_stride;
        for (int px = 0; px < 4; ++px) {
            const int idx = py * 4 + px;
            const int ai = static_cast<int>((alpha_bits >> (idx * 3)) & 0x7);
            const int ci = static_cast<int>((color_bits >> (idx * 2)) & 0x3);
            row[px * 4 + 0] = static_cast<std::uint8_t>(rgb[ci][0]);
            row[px * 4 + 1] = static_cast<std::uint8_t>(rgb[ci][1]);
            row[px * 4 + 2] = static_cast<std::uint8_t>(rgb[ci][2]);
            row[px * 4 + 3] = static_cast<std::uint8_t>(alpha[ai]);
        }
    }
}

void decode_bc3_image(const std::uint8_t* bc3, std::uint8_t* rgba, std::uint32_t width, std::uint32_t height) {
    const size_t row_stride = width * 4;
    for (std::uint32_t by = 0; by < height; by += 4) {
        for (std::uint32_t bx = 0; bx < width; bx += 4) {
            const size_t block_index = (by / 4) * (width / 4) + (bx / 4);
            decode_bc3_block(bc3 + block_index * 16, rgba + by * row_stride + bx * 4, row_stride);
        }
    }
}

// --- Encode 16 RGBA pixels (read at in_rgba + row*in_stride + col*4) into one BC3 block.
// Uses simple min/max endpoint selection. Good enough for the low-frequency
// fisheye reflection content; visual quality is forgiving here.
void encode_bc3_block(const std::uint8_t* in_rgba, size_t in_stride, std::uint8_t* block) {
    // ---- Alpha block ----
    int a_min = 255, a_max = 0;
    std::uint8_t alphas[16];
    for (int py = 0; py < 4; ++py) {
        const std::uint8_t* row = in_rgba + py * in_stride;
        for (int px = 0; px < 4; ++px) {
            const std::uint8_t a = row[px * 4 + 3];
            alphas[py * 4 + px] = a;
            if (a < a_min) a_min = a;
            if (a > a_max) a_max = a;
        }
    }
    if (a_max == a_min) a_max = std::min(255, a_min + 1); // avoid degenerate

    int alpha_ref[8];
    alpha_ref[0] = a_max;
    alpha_ref[1] = a_min;
    for (int i = 1; i < 7; ++i) alpha_ref[i + 1] = ((7 - i) * a_max + i * a_min) / 7;

    block[0] = static_cast<std::uint8_t>(a_max);
    block[1] = static_cast<std::uint8_t>(a_min);
    std::uint64_t alpha_bits = 0;
    for (int i = 0; i < 16; ++i) {
        int best = 0;
        int best_d = 0x7fffffff;
        for (int k = 0; k < 8; ++k) {
            const int d = std::abs(static_cast<int>(alphas[i]) - alpha_ref[k]);
            if (d < best_d) { best_d = d; best = k; }
        }
        alpha_bits |= (static_cast<std::uint64_t>(best) & 0x7) << (i * 3);
    }
    for (int i = 0; i < 6; ++i) block[2 + i] = static_cast<std::uint8_t>((alpha_bits >> (i * 8)) & 0xff);

    // ---- Color block: pick min/max RGB across the block as endpoints ----
    int r_min = 255, g_min = 255, b_min = 255;
    int r_max = 0,   g_max = 0,   b_max = 0;
    std::uint8_t pix[16][3];
    for (int py = 0; py < 4; ++py) {
        const std::uint8_t* row = in_rgba + py * in_stride;
        for (int px = 0; px < 4; ++px) {
            const std::uint8_t r = row[px * 4 + 0];
            const std::uint8_t g = row[px * 4 + 1];
            const std::uint8_t b = row[px * 4 + 2];
            pix[py * 4 + px][0] = r;
            pix[py * 4 + px][1] = g;
            pix[py * 4 + px][2] = b;
            if (r < r_min) r_min = r; if (r > r_max) r_max = r;
            if (g < g_min) g_min = g; if (g > g_max) g_max = g;
            if (b < b_min) b_min = b; if (b > b_max) b_max = b;
        }
    }

    // Build endpoints. c0 = max, c1 = min so that we always end up in the
    // BC1 4-color (no-punchthrough) mode (c0_565 > c1_565 typically).
    int c0[3] = { r_max, g_max, b_max };
    int c1[3] = { r_min, g_min, b_min };
    std::uint16_t c0_565 = rgb_to_565(c0[0], c0[1], c0[2]);
    std::uint16_t c1_565 = rgb_to_565(c1[0], c1[1], c1[2]);
    if (c0_565 == c1_565) {
        // Force 4-color mode by nudging one endpoint
        c1_565 = (c1_565 == 0) ? 1 : static_cast<std::uint16_t>(c1_565 - 1);
    }
    if (c0_565 < c1_565) {
        std::swap(c0_565, c1_565);
        std::swap(c0[0], c1[0]); std::swap(c0[1], c1[1]); std::swap(c0[2], c1[2]);
    }
    int ref[4][3];
    rgb_from_565(c0_565, ref[0][0], ref[0][1], ref[0][2]);
    rgb_from_565(c1_565, ref[1][0], ref[1][1], ref[1][2]);
    for (int k = 0; k < 3; ++k) {
        ref[2][k] = (2 * ref[0][k] + ref[1][k]) / 3;
        ref[3][k] = (ref[0][k] + 2 * ref[1][k]) / 3;
    }

    block[ 8] = static_cast<std::uint8_t>(c0_565 & 0xff);
    block[ 9] = static_cast<std::uint8_t>((c0_565 >> 8) & 0xff);
    block[10] = static_cast<std::uint8_t>(c1_565 & 0xff);
    block[11] = static_cast<std::uint8_t>((c1_565 >> 8) & 0xff);

    std::uint32_t color_bits = 0;
    for (int i = 0; i < 16; ++i) {
        int best = 0;
        int best_d = 0x7fffffff;
        for (int k = 0; k < 4; ++k) {
            const int dr = static_cast<int>(pix[i][0]) - ref[k][0];
            const int dg = static_cast<int>(pix[i][1]) - ref[k][1];
            const int db = static_cast<int>(pix[i][2]) - ref[k][2];
            const int d = dr * dr + dg * dg + db * db;
            if (d < best_d) { best_d = d; best = k; }
        }
        color_bits |= (static_cast<std::uint32_t>(best) & 0x3u) << (i * 2);
    }
    block[12] = static_cast<std::uint8_t>(color_bits & 0xff);
    block[13] = static_cast<std::uint8_t>((color_bits >> 8) & 0xff);
    block[14] = static_cast<std::uint8_t>((color_bits >> 16) & 0xff);
    block[15] = static_cast<std::uint8_t>((color_bits >> 24) & 0xff);
}

void encode_bc3_image(const std::uint8_t* rgba, std::uint8_t* bc3, std::uint32_t width, std::uint32_t height) {
    const size_t row_stride = width * 4;
    for (std::uint32_t by = 0; by < height; by += 4) {
        for (std::uint32_t bx = 0; bx < width; bx += 4) {
            const size_t block_index = (by / 4) * (width / 4) + (bx / 4);
            encode_bc3_block(rgba + by * row_stride + bx * 4, row_stride, bc3 + block_index * 16);
        }
    }
}

// ---------------------------------------------------------------------------
// UV remap on CPU. Bilinear sample of source with a zoom+pan UV transform.
// ---------------------------------------------------------------------------

void remap_rgba(const std::uint8_t* src, std::uint8_t* dst,
                std::uint32_t width, std::uint32_t height,
                const HmdPose& pose,
                const ProbeConfig& cfg) {
    const float inv_zoom = 1.0f / std::max(0.01f, cfg.zoom);
    // Combine rotational and positional offsets with per-axis inversion.
    // For a real flat-glass gauge reflection, head movement should produce
    // INVERSE-direction image shift (look right → reflection shifts left).
    // The invert flags default to false (same-direction, the original
    // behaviour) so the user can tune each axis in INI.
    const float rot_sign_u = cfg.rot_invert_u ? -1.0f : 1.0f;
    const float rot_sign_v = cfg.rot_invert_v ? -1.0f : 1.0f;
    const float pos_sign_u = cfg.pos_invert_u ? -1.0f : 1.0f;
    const float pos_sign_v = cfg.pos_invert_v ? -1.0f : 1.0f;

    const float ofs_u = rot_sign_u *  pose.yaw_rad   * cfg.pan_per_radian
                      + pos_sign_u *  pose.dx         * cfg.pos_sensitivity;
    const float ofs_v = rot_sign_v * -pose.pitch_rad  * cfg.pan_per_radian
                      + pos_sign_v * -pose.dy          * cfg.pos_sensitivity;

    const float w_inv = 1.0f / static_cast<float>(width);
    const float h_inv = 1.0f / static_cast<float>(height);

    for (std::uint32_t y = 0; y < height; ++y) {
        std::uint8_t* dst_row = dst + y * width * 4;
        const float v_out = (static_cast<float>(y) + 0.5f) * h_inv;
        for (std::uint32_t x = 0; x < width; ++x) {
            const float u_out = (static_cast<float>(x) + 0.5f) * w_inv;
            float u_src = (u_out - 0.5f) * inv_zoom + 0.5f + ofs_u;
            float v_src = (v_out - 0.5f) * inv_zoom + 0.5f + ofs_v;
            // Clamp
            if (u_src < 0.0f) u_src = 0.0f;
            if (u_src > 0.999999f) u_src = 0.999999f;
            if (v_src < 0.0f) v_src = 0.0f;
            if (v_src > 0.999999f) v_src = 0.999999f;

            // Bilinear sample
            const float fx = u_src * static_cast<float>(width)  - 0.5f;
            const float fy = v_src * static_cast<float>(height) - 0.5f;
            const int ix0 = std::max(0, std::min(static_cast<int>(width)  - 1, static_cast<int>(std::floor(fx))));
            const int iy0 = std::max(0, std::min(static_cast<int>(height) - 1, static_cast<int>(std::floor(fy))));
            const int ix1 = std::min(static_cast<int>(width)  - 1, ix0 + 1);
            const int iy1 = std::min(static_cast<int>(height) - 1, iy0 + 1);
            const float tx = std::max(0.0f, std::min(1.0f, fx - static_cast<float>(ix0)));
            const float ty = std::max(0.0f, std::min(1.0f, fy - static_cast<float>(iy0)));

            const std::uint8_t* p00 = src + (iy0 * width + ix0) * 4;
            const std::uint8_t* p10 = src + (iy0 * width + ix1) * 4;
            const std::uint8_t* p01 = src + (iy1 * width + ix0) * 4;
            const std::uint8_t* p11 = src + (iy1 * width + ix1) * 4;

            for (int k = 0; k < 4; ++k) {
                const float a = static_cast<float>(p00[k]) * (1 - tx) + static_cast<float>(p10[k]) * tx;
                const float b = static_cast<float>(p01[k]) * (1 - tx) + static_cast<float>(p11[k]) * tx;
                const float c = a * (1 - ty) + b * ty;
                dst_row[x * 4 + k] = static_cast<std::uint8_t>(std::max(0.0f, std::min(255.0f, c + 0.5f)));
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Texture-creation interception
// ---------------------------------------------------------------------------

// Initial-data signature check: confirm the texture really is the gauge fisheye
// before locking onto it. From the RDC analysis the sky/canopy alpha is ~0.145
// (texel float). In BC3 the alpha is stored as 8-bit; ~0.145*255 = ~37 (0x25).
// We look at a handful of texels through the BC3 alpha endpoints and require
// a reasonable consistency with that observation.
bool looks_like_gauge_initial_data(const std::uint8_t* bc3, size_t bytes) {
    if (bytes < kBc3Bytes) return false;
    // Sample alpha endpoints from a few scattered 4x4 blocks. The fisheye
    // reflection alpha is uniform-ish around 0x20-0x30.
    const size_t blocks_per_row = kGaugeSize / 4;
    const size_t sample_blocks[] = {
        blocks_per_row * 16 + 16,
        blocks_per_row * 16 + 48,
        blocks_per_row * 48 + 16,
        blocks_per_row * 48 + 48,
        blocks_per_row * 32 + 32,
    };
    int consistent = 0;
    for (size_t sb : sample_blocks) {
        const std::uint8_t a0 = bc3[sb * 16 + 0];
        const std::uint8_t a1 = bc3[sb * 16 + 1];
        const int amid = (a0 + a1) / 2;
        if (amid >= 0x10 && amid <= 0x60) ++consistent;
    }
    return consistent >= 3;
}

std::atomic_uint g_create_tex_count{0};
std::atomic_uint g_create_tex_256_count{0};
std::atomic_uint g_create_tex_bc3_count{0};

HRESULT STDMETHODCALLTYPE hooked_create_texture_2d(ID3D11Device* device,
                                                   const D3D11_TEXTURE2D_DESC* desc,
                                                   const D3D11_SUBRESOURCE_DATA* init,
                                                   ID3D11Texture2D** out_tex) {
    if (g_unloading.load() || !desc) {
        return real_create_texture_2d(device, desc, init, out_tex);
    }

    const UINT all_count = g_create_tex_count.fetch_add(1);
    const ProbeConfig cfg_local = current_config();

    // Diagnostic: log first 20 calls and any 256x256 candidate.
    if (cfg_local.verbose_create_log && (all_count < 20 || (desc->Width == kGaugeSize && desc->Height == kGaugeSize))) {
        log_line("CreateTexture2D #%u: %ux%u fmt=%d mips=%u arr=%u usage=%d cpu=0x%X bind=0x%X misc=0x%X init=%s",
                 all_count, desc->Width, desc->Height, static_cast<int>(desc->Format),
                 desc->MipLevels, desc->ArraySize,
                 static_cast<int>(desc->Usage), desc->CPUAccessFlags, desc->BindFlags, desc->MiscFlags,
                 (init && init->pSysMem) ? "yes" : "no");
    }

    // Tally counters BEFORE the candidate check so the periodic log lines
    // include them even if we don't add the texture.
    const bool size_ok    = (desc->Width == kGaugeSize && desc->Height == kGaugeSize);
    const bool format_ok  = (desc->Format == DXGI_FORMAT_BC3_UNORM_SRGB);
    if (size_ok) g_create_tex_256_count.fetch_add(1);
    if (size_ok && format_ok) g_create_tex_bc3_count.fetch_add(1);

    // RELAXED candidate criteria: 256x256 BC3_UNORM_SRGB DEFAULT with
    // SHADER_RESOURCE binding. No initial-data requirement (game uses
    // staging-copy uploads). Mip level count is whatever the game chose.
    const bool layout_ok  = (desc->ArraySize == 1);
    const bool bind_ok    = (desc->BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
    const bool usage_ok   = (desc->Usage == D3D11_USAGE_DEFAULT || desc->Usage == D3D11_USAGE_IMMUTABLE);
    const bool is_candidate = size_ok && format_ok && layout_ok && bind_ok && usage_ok && !g_source_ready.load();

    // Promote IMMUTABLE -> DEFAULT (so we can later UpdateSubresource).
    // Then create the texture. THIS APPLIES TO ALL CANDIDATES, since we
    // don't know which one is the gauge until staging-readback. The user-
    // visible effect of promoting other 256x256 BC3 textures to DEFAULT is
    // none - DEFAULT is a strict superset of IMMUTABLE's capabilities and
    // the game can still treat them as read-only.
    D3D11_TEXTURE2D_DESC mutable_desc;
    const D3D11_TEXTURE2D_DESC* desc_to_use = desc;
    if (is_candidate && desc->Usage == D3D11_USAGE_IMMUTABLE) {
        mutable_desc = *desc;
        mutable_desc.Usage = D3D11_USAGE_DEFAULT;
        mutable_desc.CPUAccessFlags = 0;
        desc_to_use = &mutable_desc;
    }

    HRESULT hr = real_create_texture_2d(device, desc_to_use, init, out_tex);
    if (FAILED(hr) || !out_tex || !*out_tex) return hr;

    if (is_candidate) {
        std::lock_guard lock(g_candidates_mutex);
        if (g_candidates.size() < kMaxCandidates) {
            (*out_tex)->AddRef();
            g_candidates.push_back(GaugeCandidate{ *out_tex, desc->MipLevels, 0 });
            if (g_candidates.size() <= 32 || (g_candidates.size() % 50) == 0) {
                log_line("Added candidate #%zu: tex=%p mips=%u (total candidates: %zu)",
                         g_candidates.size() - 1, (void*)*out_tex, desc->MipLevels, g_candidates.size());
            }
        }
    }
    return hr;
}

// Create a temporary STAGING + CPU_READ texture matching one mip of the
// candidate, copy mip 0 to it, map for read, examine alpha endpoints. If the
// signature matches, decode the full mip 0 to RGBA8 and lock onto this
// candidate as the gauge.
bool try_identify_candidate(ID3D11DeviceContext* ctx, GaugeCandidate& cand) {
    if (!ctx || !cand.tex) return false;

    ID3D11Device* device = nullptr;
    ctx->GetDevice(&device);
    if (!device) return false;

    D3D11_TEXTURE2D_DESC src_desc{};
    cand.tex->GetDesc(&src_desc);

    // Create a staging matching mip 0.
    D3D11_TEXTURE2D_DESC staging_desc = src_desc;
    staging_desc.MipLevels = 1;
    staging_desc.ArraySize = 1;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging_desc.MiscFlags = 0;
    staging_desc.SampleDesc.Count = 1;
    staging_desc.SampleDesc.Quality = 0;

    ID3D11Texture2D* staging = nullptr;
    HRESULT hr = device->CreateTexture2D(&staging_desc, nullptr, &staging);
    device->Release();
    if (FAILED(hr) || !staging) return false;

    // Copy mip 0 of the candidate into the staging.
    ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, cand.tex, 0, nullptr);

    // Map and inspect.
    D3D11_MAPPED_SUBRESOURCE m{};
    hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr) || !m.pData) {
        staging->Release();
        return false;
    }

    const std::uint8_t* bc3 = static_cast<const std::uint8_t*>(m.pData);
    const UINT row_pitch = m.RowPitch;  // bytes per row of blocks. Expected (W/4)*16 = 1024.
    const UINT expected_row_pitch = (kGaugeSize / 4) * 16;

    // Inspect alpha endpoints at 5 probe block positions. row_pitch may differ
    // from "tight" pitch when the staging has padding.
    const size_t blocks_per_row = kGaugeSize / 4;
    const size_t probe_blocks[5] = {
        blocks_per_row * 16 + 16, blocks_per_row * 16 + 48,
        blocks_per_row * 48 + 16, blocks_per_row * 48 + 48,
        blocks_per_row * 32 + 32,
    };
    int consistent = 0;
    std::uint8_t probe_alphas[10]{};
    for (size_t i = 0; i < 5; ++i) {
        const size_t sb = probe_blocks[i];
        const size_t by = sb / blocks_per_row;
        const size_t bx = sb % blocks_per_row;
        const size_t row_offset = by * row_pitch;
        const size_t block_offset = row_offset + bx * 16;
        const std::uint8_t a0 = bc3[block_offset + 0];
        const std::uint8_t a1 = bc3[block_offset + 1];
        probe_alphas[i * 2 + 0] = a0;
        probe_alphas[i * 2 + 1] = a1;
        const int amid = (a0 + a1) / 2;
        if (amid >= 0x10 && amid <= 0x60) ++consistent;
    }

    const ProbeConfig cfg = current_config();
    const bool sig_pass = cfg.ignore_signature || (consistent >= 3);

    // Diagnostic log for the FIRST few attempts on each candidate.
    if (cand.check_attempts < 3) {
        log_line("Candidate check tex=%p attempt=%u rowPitch=%u "
                 "alphas=[%02X/%02X %02X/%02X %02X/%02X %02X/%02X %02X/%02X] consistent=%d sig_pass=%d",
                 (void*)cand.tex, cand.check_attempts, row_pitch,
                 probe_alphas[0], probe_alphas[1], probe_alphas[2], probe_alphas[3],
                 probe_alphas[4], probe_alphas[5], probe_alphas[6], probe_alphas[7],
                 probe_alphas[8], probe_alphas[9], consistent, sig_pass ? 1 : 0);
    }

    if (sig_pass) {
        // Decode the full mip 0 to RGBA8. Need to handle row_pitch padding.
        std::vector<std::uint8_t> packed_bc3(kBc3Bytes, 0);
        if (row_pitch == expected_row_pitch) {
            memcpy(packed_bc3.data(), bc3, kBc3Bytes);
        } else {
            const size_t rows_of_blocks = kGaugeSize / 4;
            for (size_t r = 0; r < rows_of_blocks; ++r) {
                memcpy(packed_bc3.data() + r * expected_row_pitch,
                       bc3 + r * row_pitch,
                       expected_row_pitch);
            }
        }
        ctx->Unmap(staging, 0);
        staging->Release();

        {
            std::lock_guard lock(g_gauge_mutex);
            // Save the original BC3 so we can restore on unload.
            g_original_bc3 = packed_bc3;
            g_source_rgba.assign(kRgbaBytes, 0);
            g_remap_rgba.assign(kRgbaBytes, 0);
            g_bc3_buffer.assign(kBc3Bytes, 0);
            decode_bc3_image(packed_bc3.data(), g_source_rgba.data(), kGaugeSize, kGaugeSize);
        }
        g_gauge_texture.store(cand.tex);
        g_source_ready.store(true);
        log_line("GAUGE CONFIRMED: tex=%p (via %s after %u attempts)",
                 (void*)cand.tex,
                 cfg.ignore_signature ? "ignore_signature override" : "alpha-range signature",
                 cand.check_attempts);
        return true;
    }

    ctx->Unmap(staging, 0);
    staging->Release();
    g_signature_fail_count.fetch_add(1);
    return false;
}

// Iterate candidates one per call. Cycles through the list, retrying
// candidates whose content hasn't been uploaded yet on previous passes.
// Throttled to ~10 Hz so we don't create a staging texture 3x/frame.
void try_identify_one(ID3D11DeviceContext* ctx) {
    if (g_source_ready.load()) return;

    const ULONGLONG now = GetTickCount64();
    ULONGLONG last = g_last_identify_ms.load();
    if (now - last < 100) return; // ~10 Hz cap
    if (!g_last_identify_ms.compare_exchange_strong(last, now)) return;

    GaugeCandidate cand{};
    {
        std::lock_guard lock(g_candidates_mutex);
        if (g_candidates.empty()) return;
        const size_t n = g_candidates.size();
        const size_t idx = g_next_check_index.fetch_add(1) % n;
        cand = g_candidates[idx];
        g_candidates[idx].check_attempts += 1;
    }

    const bool matched = try_identify_candidate(ctx, cand);

    if (matched) {
        // Release every other candidate; keep only the matched one.
        std::lock_guard lock(g_candidates_mutex);
        for (auto& c : g_candidates) {
            if (c.tex && c.tex != cand.tex) c.tex->Release();
        }
        g_candidates.clear();
    }
}

// ---------------------------------------------------------------------------
// Per-frame texture update (called from ClearRenderTargetView hook)
// ---------------------------------------------------------------------------

bool is_eye_sized_rtv(ID3D11RenderTargetView* rtv) {
    if (!rtv) return false;
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    if (!res) return false;
    ID3D11Texture2D* tex = nullptr;
    HRESULT hr = res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex));
    res->Release();
    if (FAILED(hr) || !tex) return false;
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    tex->Release();
    return desc.Width == kEyeWidth && desc.Height == kEyeHeight;
}

void update_gauge_texture(ID3D11DeviceContext* ctx) {
    if (g_unloading.load() || !ctx) return;
    if (!g_source_ready.load()) return;

    const ProbeConfig cfg = current_config();
    if (!cfg.gauge_reflection_enabled) return;

    // Throttle updates. Game clears ~3 eye-sized RTs per frame so without this
    // we run the BC3 encode 3x per frame, blowing the CPU budget.
    const UINT interval_ms = std::max(1u, 1000u / std::max(1u, cfg.update_rate_hz));
    const ULONGLONG now = GetTickCount64();
    ULONGLONG last = g_last_update_ms.load();
    if (now - last < interval_ms) return;
    if (!g_last_update_ms.compare_exchange_strong(last, now)) return;

    ID3D11Texture2D* tex = g_gauge_texture.load();
    if (!tex) return;

    HmdPose pose;
    query_hmd_pose(pose);

    // Exponential smoothing to reduce jitter from tracking noise and
    // throttle-induced snap updates.  smoothing=0 → raw, 0.6 → comfortable.
    {
        const float alpha = cfg.pose_smoothing;
        if (!g_smooth_initialized) {
            g_smooth_yaw   = pose.yaw_rad;
            g_smooth_pitch = pose.pitch_rad;
            g_smooth_dx    = pose.dx;
            g_smooth_dy    = pose.dy;
            g_smooth_dz    = pose.dz;
            g_smooth_initialized = true;
        } else {
            g_smooth_yaw   = alpha * g_smooth_yaw   + (1.0f - alpha) * pose.yaw_rad;
            g_smooth_pitch = alpha * g_smooth_pitch + (1.0f - alpha) * pose.pitch_rad;
            g_smooth_dx    = alpha * g_smooth_dx    + (1.0f - alpha) * pose.dx;
            g_smooth_dy    = alpha * g_smooth_dy    + (1.0f - alpha) * pose.dy;
            g_smooth_dz    = alpha * g_smooth_dz    + (1.0f - alpha) * pose.dz;
        }
        pose.yaw_rad   = g_smooth_yaw;
        pose.pitch_rad = g_smooth_pitch;
        pose.dx = g_smooth_dx;
        pose.dy = g_smooth_dy;
        pose.dz = g_smooth_dz;
    }

    {
        std::lock_guard lock(g_gauge_mutex);
        if (g_source_rgba.size() != kRgbaBytes || g_remap_rgba.size() != kRgbaBytes || g_bc3_buffer.size() != kBc3Bytes) {
            return;
        }
        remap_rgba(g_source_rgba.data(), g_remap_rgba.data(),
                   kGaugeSize, kGaugeSize,
                   pose, cfg);
        encode_bc3_image(g_remap_rgba.data(), g_bc3_buffer.data(), kGaugeSize, kGaugeSize);

        ctx->UpdateSubresource(tex, 0, nullptr, g_bc3_buffer.data(),
                               static_cast<UINT>((kGaugeSize / 4) * 16),
                               0);
    }

    const UINT n = g_update_count.fetch_add(1);
    if (n < 8 || (n % 600) == 0) {
        log_line("Gauge texture update #%u pitch=%.3f yaw=%.3f dx=%.3f dy=%.3f dz=%.3f zoom=%.3f hz=%u",
                 n, pose.pitch_rad, pose.yaw_rad, pose.dx, pose.dy, pose.dz, cfg.zoom, cfg.update_rate_hz);
    }
}

// ---------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------

void STDMETHODCALLTYPE hooked_clear_render_target_view(ID3D11DeviceContext* ctx,
                                                       ID3D11RenderTargetView* rtv,
                                                       const FLOAT color_rgba[4]) {
    if (!g_unloading.load() && is_eye_sized_rtv(rtv)) {
        const UINT idx = g_clear_count.fetch_add(1);
        // Identification phase: while we don't yet have the gauge texture,
        // do one staging-readback per fire to check the next candidate.
        if (!g_source_ready.load()) {
            try_identify_one(ctx);
        } else {
            update_gauge_texture(ctx);
        }
        if (idx < 6 || (idx % 600) == 0) {
            size_t cand_count = 0;
            {
                std::lock_guard lock(g_candidates_mutex);
                cand_count = g_candidates.size();
            }
            log_line("Eye-sized clear #%u. CreateTex2D total=%u, 256x256=%u, BC3=%u | candidates=%zu, check_idx=%u, sig_fails=%u, captured=%d, updates=%u",
                     idx,
                     g_create_tex_count.load(),
                     g_create_tex_256_count.load(),
                     g_create_tex_bc3_count.load(),
                     cand_count,
                     g_next_check_index.load(),
                     g_signature_fail_count.load(),
                     g_source_ready.load() ? 1 : 0,
                     g_update_count.load());
        }
    }
    real_clear_render_target_view(ctx, rtv, color_rgba);
}

// ---------------------------------------------------------------------------
// Hook installation
// ---------------------------------------------------------------------------

bool install_d3d11_hooks() {
    D3D_FEATURE_LEVEL feature_level{};
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                   D3D11_SDK_VERSION, &device, &feature_level, &context);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                               D3D11_SDK_VERSION, &device, &feature_level, &context);
    }
    if (FAILED(hr) || !device || !context) {
        log_line("D3D11CreateDevice failed: 0x%08x", hr);
        return false;
    }

    // Device vtable slot 5 = CreateTexture2D. Shared module-memory vtable.
    void** dev_vt = *reinterpret_cast<void***>(device);
    // Context vtable slot 50 = ClearRenderTargetView; we inline-hook the
    // shared function in d3d11.dll, not the per-instance vtable slot.
    void** ctx_vt = *reinterpret_cast<void***>(context);
    void* clear_rtv_addr = ctx_vt[50];

    bool ok_create = install_vtable_hook(&dev_vt[5],
                                         reinterpret_cast<void*>(&hooked_create_texture_2d),
                                         g_create_tex_hook,
                                         reinterpret_cast<void**>(&real_create_texture_2d));
    bool ok_clear = install_inline_hook(clear_rtv_addr,
                                        reinterpret_cast<void*>(&hooked_clear_render_target_view),
                                        g_clear_rtv_hook,
                                        reinterpret_cast<void**>(&real_clear_render_target_view));

    log_line("D3D11 hooks: CreateTexture2D=%s (vtable) slot=%p real=%p hook=%p",
             ok_create ? "ok" : "FAIL", (void*)&dev_vt[5],
             (void*)real_create_texture_2d, (void*)&hooked_create_texture_2d);
    log_line("D3D11 hooks: ClearRenderTargetView=%s (inline) target=%p real=%p hook=%p",
             ok_clear ? "ok" : "FAIL", clear_rtv_addr,
             (void*)real_clear_render_target_view, (void*)&hooked_clear_render_target_view);

    context->Release();
    device->Release();
    return ok_create && ok_clear;
}

bool acquire_singleton() {
    g_singleton_mutex = CreateMutexW(nullptr, TRUE, L"Local\\ClodVrOverlayProbe_SingleInstance");
    if (!g_singleton_mutex) {
        log_line("Single-instance mutex creation failed: %lu", GetLastError());
        return false;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        log_line("Another ClodVrOverlayProbe instance is already active; not installing hooks");
        CloseHandle(g_singleton_mutex);
        g_singleton_mutex = nullptr;
        return false;
    }
    g_owns_singleton = true;
    return true;
}

void release_singleton() {
    if (!g_singleton_mutex) return;
    if (g_owns_singleton) {
        ReleaseMutex(g_singleton_mutex);
        g_owns_singleton = false;
    }
    CloseHandle(g_singleton_mutex);
    g_singleton_mutex = nullptr;
}

DWORD WINAPI worker_thread(void*) {
    char temp_path[MAX_PATH]{};
    GetTempPathA(MAX_PATH, temp_path);
    const std::string log_path = std::string(temp_path) + "ClodVrOverlayProbe.log";
    fopen_s(&g_log, log_path.c_str(), "w");

    log_line("ClodVrOverlayProbe (gauge reflection test, Option A: UpdateSubresource) loaded");
    g_config_path = default_config_path();
    reload_config_if_needed(true);
    const std::string disable_path = std::string(temp_path) + "ClodVrOverlayProbe.disable";
    if (GetFileAttributesA(disable_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        log_line("Disable file present, not installing hooks: %s", disable_path.c_str());
        return 0;
    }

    if (!acquire_singleton()) return 0;

    install_d3d11_hooks();
    log_line("Initialisation complete. Awaiting CreateTexture2D for the gauge fisheye.");
    return 0;
}

void release_resources() {
    {
        std::lock_guard lock(g_candidates_mutex);
        for (auto& c : g_candidates) {
            if (c.tex) c.tex->Release();
        }
        g_candidates.clear();
    }
    std::lock_guard lock(g_gauge_mutex);
    g_source_rgba.clear();
    g_source_rgba.shrink_to_fit();
    g_remap_rgba.clear();
    g_remap_rgba.shrink_to_fit();
    g_bc3_buffer.clear();
    g_bc3_buffer.shrink_to_fit();
    g_original_bc3.clear();
    g_original_bc3.shrink_to_fit();
    g_gauge_texture.store(nullptr);
    g_source_ready.store(false);
    g_smooth_initialized = false;
}

DWORD WINAPI unload_thread(void*) {
    g_unloading.store(true);
    log_line("Unload requested");
    Sleep(100);

    // Restore the original gauge texture so it looks correct after unload.
    {
        std::lock_guard lock(g_gauge_mutex);
        ID3D11Texture2D* tex = g_gauge_texture.load();
        if (tex && g_original_bc3.size() == kBc3Bytes) {
            ID3D11Device* dev = nullptr;
            tex->GetDevice(&dev);
            if (dev) {
                ID3D11DeviceContext* ctx = nullptr;
                dev->GetImmediateContext(&ctx);
                if (ctx) {
                    ctx->UpdateSubresource(tex, 0, nullptr, g_original_bc3.data(),
                                           static_cast<UINT>((kGaugeSize / 4) * 16), 0);
                    log_line("Restored original gauge texture on unload");
                    ctx->Release();
                }
                dev->Release();
            }
        }
    }

    remove_inline_hook(g_clear_rtv_hook);
    remove_vtable_hook(g_create_tex_hook);
    release_resources();
    release_singleton();

    log_line("Hooks removed, unloading DLL. updates=%u clears=%u",
             g_update_count.load(), g_clear_count.load());
    {
        std::lock_guard lock(g_log_mutex);
        if (g_log) {
            fclose(g_log);
            g_log = nullptr;
        }
    }

    FreeLibraryAndExitThread(g_module, 0);
    return 0;
}

} // namespace

extern "C" __declspec(dllexport) DWORD WINAPI ClodVrOverlayProbe_Unload(void*) {
    HANDLE thread = CreateThread(nullptr, 0, unload_thread, nullptr, 0, nullptr);
    if (thread) {
        CloseHandle(thread);
        return 0;
    }
    return GetLastError();
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
        HANDLE thread = CreateThread(nullptr, 0, worker_thread, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    return TRUE;
}

#pragma once
// Process-wide runtime state and the services HLE code builds on: guest
// memory access, calling back into lifted code, guest threads.

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "runtime/ctx.h"
#include "runtime/guest_alloc.h"
#include "runtime/guest_memory.h"
#include "runtime/pe_image.h"
#include "runtime/platform.h"

namespace recomp {

namespace gfx {
struct RayShadow;             // gfx/device.h
struct RayReflection;         // gfx/device.h
struct RayDenoise;            // gfx/device.h
struct RayForwardReflection;  // gfx/device.h
struct RayForwardShadow;      // gfx/device.h
struct RayLightVolume;        // gfx/device.h
struct RayManyLights;         // gfx/device.h
struct RayOcclusion;          // gfx/device.h
}  // namespace gfx

// What the runtime needs to know about the game it runs. Filled in by the
// game's main() and passed to RunProcess.
struct GameConfig {
  // Short id, e.g. "game": the per-user data directory is
  // $XDG_DATA_HOME/<id>, and dev/test switches are read from environment
  // variables named <ID>_<SWITCH> (GAME_TRACE, ...).
  std::string id;
  // Where the game believes it is installed, e.g. "C:\Games\Game";
  // guest paths below it map onto the host game directory.
  std::string guest_dir;
  // The EXE's file name in guest_dir (GetModuleFileName, command line);
  // may be in a subfolder ("bin\\game.exe").
  std::string exe_name;
  // The process's initial current directory (a guest path), for games that
  // are started from a subfolder of their install; empty = guest_dir.
  std::string current_dir;

  // Registry values the retail installer would have written, seeded on
  // the first run (the registry file does not exist yet). Keys are full
  // paths with the root abbreviated: "HKLM\Software\...".
  struct RegistryString {
    std::string key, name, value;
  };
  std::vector<RegistryString> registry;

  // Optional: where the game keeps its own cursor and how it scales
  // pointer movement, for games that re-centre the pointer every frame
  // and move their cursor by the delta (user32 GetCursorPos keeps that
  // cursor under the host pointer). `userdata` is GWL_USERDATA of the
  // game's main window. Returns false if not available yet.
  bool (*game_cursor)(uint32_t userdata, int32_t* x, int32_t* y, float* kx,
                      float* ky) = nullptr;

  // How a game window that covers the whole screen the game sees (a
  // fullscreen window after a display mode change, DirectDraw exclusive
  // mode) is shown on the host. The frame keeps its aspect either way
  // (black bars where it differs from the screen's). <ID>_FULLSCREEN=
  // window|desktop|exclusive overrides it; automated runs (<ID>_BACKGROUND)
  // default to window.
  enum class Fullscreen {
    Window,     // a host window of the mode's size
    Desktop,    // borderless fullscreen at the desktop's resolution
    Exclusive,  // fullscreen in the host display mode closest to the game's
  };
  Fullscreen fullscreen = Fullscreen::Desktop;
  // macOS: fullscreen as a Space of its own (entered by animation), as
  // the green button does: what Game Mode needs. Otherwise a borderless
  // window over the whole display, at once (a window just being shown or
  // resized can miss the animation and stay a window).
  bool mac_fullscreen_space = false;

  // Post-process anti-aliasing (SMAA 1x) of the presented frame (SDL_GPU
  // backend); <ID>_AA=0|1 overrides.
  bool post_aa = false;
  // Anisotropic filtering at least this (2..16) for the game's mipmapped
  // textures; 0 keeps the game's own. <ID>_ANISO overrides.
  int anisotropy = 0;
  // Depth computed from w (gfx::Device::SetDepthFromW; RECOMP_DEPTH_FROM_W=0
  // turns it off): the vertex shader constants c[n]..c[n + 3] that hold
  // the world-view-projection the game's shaders transform positions with
  // (rows, for row vectors; -1: none), and, optional, the near and far
  // planes of the projection it draws with now (from its own camera
  // state, on the drawing thread; false if none).
  int wvp_register = -1;
  bool (*depth_planes)(float* near_plane, float* far_plane) = nullptr;
  // Ray tracing (gfx::Device::SetRayTracing, <ID>_RT): the vertex shader
  // constants c[n]..c[n + 3] that hold the object-to-world matrix of each
  // draw (rows, for row vectors); -1: not known, no draw is ray traced.
  // Optional: a filter called on the drawing thread for each draw that
  // would be traced, with its vertex shader constants and primitive count;
  // false leaves it out (geometry that moves with the camera and writes
  // depth, a sky dome, say). `captured`: a draw whose positions only its
  // vertex shader makes (skinned, displaced, per instance), whose shader
  // need not read the world registers (they may be another draw's).
  // `other_view`: a draw of another pass (ray_other_pass_casters).
  int world_register = -1;
  bool (*ray_draw_filter)(const float (*vs_float)[4], uint32_t primitives, bool captured, bool other_view) = nullptr;
  // Optional: where alpha-tested (or texkill) draws' alpha comes from, by
  // pixel shader (gfx::Device::RayTracing::alpha_source); null: found from
  // the shaders.
  bool (*ray_alpha_source)(uint64_t ps_hash, uint32_t* sampler, uint32_t* texcoord) = nullptr;
  // Ray-traced shadows (<ID>_RT=shadows or reflections, gfx::
  // RayTracedShadows): called for each Direct3D 9 pixel shader, after
  // shader_tokens, while shadows are traced; true for one that reads the
  // traced shadow mask in place of a shadow lookup of its own (one
  // shader_tokens made so, say), with where (gfx::RayShadow: the mask's
  // sampler, the depth's sampler, the light direction's register and which
  // way it points; or, for a local light's volume drawn one light a draw,
  // the registers of its position, radius and cone and the lamp's gap).
  // Null: no shader does.
  bool (*ray_shadow_consumer)(const std::vector<uint32_t>& tokens, gfx::RayShadow* out) = nullptr;
  // Ray-traced reflections (<ID>_RT=reflections, gfx::RayTracedReflections):
  // likewise, true for a pixel shader that reads the traced reflections in
  // place of an environment map's sample of its own, with where and what
  // they are traced from (gfx::RayReflection). Null: no shader does.
  bool (*ray_reflection_consumer)(const std::vector<uint32_t>& tokens, gfx::RayReflection* out) = nullptr;
  // Ray-traced reflections in forward pixel shaders (gfx::
  // RayTracedForwardReflections): likewise, true for a pixel shader whose
  // reads of a sampler should become ray queries of its own, with which
  // sampler, the input holding the ray's start and what the hits are lit
  // with (gfx::RayForwardReflection; the read's coordinate is the ray's
  // direction). The shader is translated so (hlsl::TranslateOptions::
  // ray_reflection). Null: no shader is.
  bool (*ray_forward_reflection_consumer)(const std::vector<uint32_t>& tokens,
                                          gfx::RayForwardReflection* out) = nullptr;
  // Ray-traced shadows in forward pixel shaders (gfx::RayTracedShadows):
  // likewise, true for a pixel shader whose reads of a sampler should
  // become shadow rays of its own toward the far light, with which sampler
  // and the light's register (gfx::RayForwardShadow; the read's coordinate
  // is the point, world space). The shader is translated so (hlsl::
  // TranslateOptions::ray_shadow): lit where the device cannot trace them.
  // Null: no shader is.
  bool (*ray_forward_shadow_consumer)(const std::vector<uint32_t>& tokens, gfx::RayForwardShadow* out) = nullptr;
  // Denoising of the lit scene (gfx::Device::RayTracing::denoise): called
  // for each Direct3D 9 pixel shader, after shader_tokens, while ray tracing
  // is on; true for the deferred lighting pass's shaders (the colour target
  // they draw is the lit scene; where their G-buffer is) and for the
  // post-process shaders that read the lit scene (which sampler), with
  // which (gfx::RayDenoise). Null: nothing is denoised.
  bool (*ray_denoise_consumer)(const std::vector<uint32_t>& tokens, gfx::RayDenoise* out) = nullptr;
  // The local lights lit by the device itself (gfx::Device::RayTracing::
  // many_lights, <ID>_RT_MANY_LIGHTS): called for each Direct3D 9 pixel
  // shader, after shader_tokens, while shadows are traced; true for the
  // deferred lighting's shaders that name its G-buffer or draw local
  // lights' volumes (gfx::RayLightVolume). Null: none is lit so.
  bool (*ray_light_volume_consumer)(const std::vector<uint32_t>& tokens, gfx::RayLightVolume* out) = nullptr;
  // How those lights light a pixel (the models, pixel classes and lamp gap)
  // and whether they do by default (its mode; <ID>_RT_MANY_LIGHTS
  // overrides it), kept by the game for the run. Null: none.
  const gfx::RayManyLights* ray_many_lights = nullptr;
  // Ray-traced ambient occlusion (gfx::Device::RayTracing::occlusion_radius,
  // <ID>_RT_OCCLUSION=0 off): called for each Direct3D 9 pixel shader, after
  // shader_tokens, while shadows are traced; true for one that reads it
  // (gfx::RayOcclusion). Null: none; ray_occlusion_radius its rays' length.
  bool (*ray_occlusion_consumer)(const std::vector<uint32_t>& tokens, gfx::RayOcclusion* out) = nullptr;
  float ray_occlusion_radius = 0.0f;
  // The far light bounced once (gfx::Device::RayTracing::bounce_distance):
  // the consumer's shaders read it where they would the occlusion. 0: none.
  float ray_bounce_distance = 0.0f;
  // Optional: where draws' albedo comes from, by pixel shader (gfx::Device::
  // RayTracing::albedo_source); null: found from the draw.
  bool (*ray_albedo_source)(uint64_t ps_hash, uint32_t* sampler, uint32_t* texcoord) = nullptr;
  // Static draws of the game's other passes that write depth and no colour
  // (its shadow maps' casters) in the ray-traced scene, placed by the world
  // register (gfx::Device::RayTracing::other_passes); false where those
  // passes keep something else there. ray_other_color_passes: also passes
  // that write colour (other_color_passes; ray_draw_filter then picks).
  bool ray_other_pass_casters = true, ray_other_color_passes = false;

  // Physical memory a 32-bit guest is told the machine has
  // (GlobalMemoryStatus[Ex]), in MiB; available is three quarters of it.
  // Games check a minimum (GTA IV wants 1.5 GiB) or size caches from it.
  uint32_t total_phys_mb = 1024;

  // Called on ExitProcess, which ends the process at once (_Exit): what
  // must still happen, such as an instrumented build writing its profile
  // (RECOMP_PGO=generate).
  void (*before_exit)() = nullptr;

  // Optional: the host scheduling class of a guest thread, chosen by what
  // it runs rather than by its Windows priority (games give their busiest
  // threads any priority, and on Apple silicon the class decides between
  // performance and efficiency cores). Called on the thread as it starts,
  // with its start routine and argument (0 for the process's main thread);
  // a game that starts its threads through a wrapper of its own looks
  // through it. False for a thread it does not know: that one keeps the
  // class mapped from its priority (platform::SetThreadPriorityClass). A
  // thread given a class here keeps it; SetThreadPriority leaves it be.
  bool (*thread_qos)(gaddr entry, uint64_t param, platform::ThreadQos* out) = nullptr;

  // A window of another process the game sends messages to (its launcher,
  // say), answered by the port: called for every SendMessage first; true
  // if handled, with the result in *result.
  bool (*send_message)(uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam,
                       uint32_t* result) = nullptr;

  // The graphics adapter Direct3D reports (GetAdapterIdentifier). Games
  // pick shader sets and workarounds by vendor; 0 is none known.
  uint32_t gpu_vendor_id = 0, gpu_device_id = 0;
  std::string gpu_description;  // empty: the runtime's own name

  // Install files the game reads, with text appended: the game's own
  // config extended by the port (extra key bindings, say). Written into
  // the overlay at every start from the install's copy, so they follow it.
  struct FileAppend {
    std::string name;  // below guest_dir, e.g. "engine\\binds_pc.cfg"
    std::string text;
  };
  std::vector<FileAppend> file_appends;

  // Optional: install files read in place of others (guest path in, the
  // one to read instead out, or "" for itself), e.g. a game's keyboard
  // prompt images swapped for a pad's while one is connected.
  std::string (*read_redirect)(const std::string& guest_path) = nullptr;

  // Optional: a Direct3D 9 shader's bytecode before it is translated, to
  // correct a bug in the game's own shaders.
  void (*shader_tokens)(std::vector<uint32_t>& tokens) = nullptr;

  // Video memory DirectDraw reports, in MB. Games pick detail settings
  // from it; a game's best profile may need more than the default.
  uint32_t video_memory_mb = 64;

  // The user's language, a Windows LANGID (0x0419: Russian): what
  // GetUserDefaultLangID, GetUserDefaultUILanguage and
  // GetSystemDefaultUILanguage answer, and with the default sort order
  // GetUserDefaultLCID; a locale IsValidLocale accepts and
  // EnumSystemLocalesA lists, besides US English. Games pick the language
  // of their text from it. Never a neutral id (0x0019): a primary language
  // and a sublanguage. Code pages and GetLocaleInfo stay those of US
  // English. <ID>_LANG_ID=0x0419 (0x required) overrides.
  uint16_t user_lang_id = 0x0409;

  // DLLs the game loads itself (LoadLibrary) whose code is lifted with
  // the EXE (recomp_lift --module), e.g. a game logic DLL. They
  // are read from guest_dir (the host game directory) by file name.
  struct LiftedDll {
    std::string name;   // file name, e.g. "game.dll"
    uint32_t base = 0;  // the lifter's --base for it; 0 = preferred base
  };
  std::vector<LiftedDll> lifted_dlls;
};

// The running game's configuration (valid once RunProcess has started).
const GameConfig& Game();

// Dev/test switch `name` from the environment: getenv("<ID>_<name>"),
// e.g. Env("TRACE") reads GAME_TRACE for id "game". Null if unset.
const char* Env(const char* name);

// Processors reported to the game (PEB, GetSystemInfo): never 1. Games
// that see one CPU may install uniprocessor lock functions (plain inc/dec),
// which corrupt their data once their threads really run in parallel.
uint32_t GuestProcessorCount();

// Fixed guest layout (see ARCHITECTURE.md). TEBs grow down from kTebTop.
inline constexpr uint32_t kPebVa = 0x7FFDF000;
inline constexpr uint32_t kTebTop = 0x7FFDE000;
inline constexpr uint32_t kTebStride = 0x1000;
// Return address pushed when the host calls into guest code; reaching it
// means the guest function returned to us.
inline constexpr uint32_t kReturnToHost = kThunkBase + kThunkRegionSize - 0x10;

// x64 guests (ARCHITECTURE.md, "64-bit guests"): a 64 GiB arena with
// nothing below 4 GiB. From the top: the thunks (pe_image.h), the pseudo
// module handles (hle.h), the PEB, then TEBs growing down (two pages each:
// the x64 TEB is 0x1838 bytes); the allocator hands out the rest above
// 4 GiB.
inline constexpr unsigned kArenaBits64 = 36;
inline constexpr gaddr kUserLo64 = 0x100000000;
inline constexpr gaddr kPebVa64 = 0xFFD000000;
inline constexpr gaddr kTebTop64 = kPebVa64;
inline constexpr uint32_t kTebStride64 = 0x2000;
inline constexpr gaddr kTebLo64 = kTebTop64 - 0x1000000;  // room for 2048
inline constexpr gaddr kReturnToHost64 = kThunkBase64 + kThunkRegionSize - 0x10;

// A lifted DLL (GameConfig::lifted_dlls). All of them are mapped at
// startup, so their address ranges stay free; LoadLibrary makes one
// visible and runs its DllMain.
struct Module {
  std::string name;  // lower case, e.g. "game.dll"
  std::string host_path;
  gaddr base = 0;    // where the lifter put it; 0 = preferred base
  PeImage img;
  int refs = 0;        // LoadLibrary count (under kernel32's loader lock)
  bool stale = false;  // has run since it was mapped: map afresh on load
  int tls_index = -1;  // its static TLS slot, -1: none
};

struct Process {
  GameConfig game;
  GuestMemory mem;
  PeImage img;
  std::vector<Module> modules;  // fixed after startup
  GuestAllocator vm;     // VirtualAlloc-style regions
  std::string game_dir;  // host path of the game install, no trailing '/'
  std::string game_args; // appended to the guest command line
  bool x64 = false;      // the EXE is a PE32+ AMD64 image (Win64 ABI)
  gaddr process_heap = 0;
  gaddr cmdline_a = 0, cmdline_w = 0;
  gaddr environ_a = 0, environ_w = 0;
  std::atomic<uint32_t> next_tid{0x100};
};

extern Process* g_proc;

struct Thread {
  Ctx ctx;
  uint32_t tid = 0;
  // SetThreadPriority before the thread started; applied on its host thread
  // when it starts (platform::SetThreadPriorityClass).
  int priority = 0;
  // Its host class came from GameConfig::thread_qos: priorities no longer
  // change it.
  bool qos_fixed = false;
  gaddr teb = 0;
  gaddr stack_lo = 0, stack_hi = 0;
};

// Per-host-thread pointer to the guest thread running on it.
Thread* CurrentThread();
// Calls fn for every guest thread created so far (finished ones too),
// holding the thread list's lock.
void ForEachThread(const std::function<void(Thread&)>& fn);

// Guest memory helpers for HLE code.
inline uint8_t* GPtr(gaddr va) { return g_proc->mem.ptr(va); }
inline uint32_t Rd32(gaddr va) { return g_proc->mem.read<uint32_t>(va); }
inline uint16_t Rd16(gaddr va) { return g_proc->mem.read<uint16_t>(va); }
inline uint8_t Rd8(gaddr va) { return g_proc->mem.read<uint8_t>(va); }
inline void Wr32(gaddr va, uint32_t v) { g_proc->mem.write<uint32_t>(va, v); }
inline uint64_t Rd64(gaddr va) { return g_proc->mem.read<uint64_t>(va); }
inline void Wr64(gaddr va, uint64_t v) { g_proc->mem.write<uint64_t>(va, v); }
inline void Wr16(gaddr va, uint16_t v) { g_proc->mem.write<uint16_t>(va, v); }
inline void Wr8(gaddr va, uint8_t v) { g_proc->mem.write<uint8_t>(va, v); }
// A guest pointer stored in guest memory: 4 bytes in 32-bit guests, 8 in
// x64 ones.
inline gaddr RdPtr(gaddr va) { return g_proc->x64 ? Rd64(va) : Rd32(va); }
inline void WrPtr(gaddr va, gaddr v) {
  if (g_proc->x64)
    Wr64(va, v);
  else
    Wr32(va, uint32_t(v));
}
std::string GStr(gaddr va);                  // NUL-terminated char*
std::u16string GWStr(gaddr va);              // NUL-terminated WCHAR*
void PutStr(gaddr va, const std::string& s); // writes s + NUL
void PutWStr(gaddr va, const std::string& s); // ASCII s as WCHARs + NUL

// The EXE's or a lifted DLL's image containing va, or null.
const PeImage* ImageAt(gaddr va);

// (Re)maps lifted DLL m from its file: fresh data, imports bound.
void MapModule(Module& m);

// IAT value for a static import dll!name of the EXE or a lifted DLL: the
// export itself when dll is a lifted DLL, otherwise its HLE thunk.
gaddr BindImport(const std::string& dll, const std::string& name);

// Calls guest function `va` with stdcall/cdecl arguments from the host
// (WndProc, enumeration callbacks, thread start routines). Returns eax.
// Handles both conventions: the stack pointer is restored afterwards. In
// x64 processes the Win64 convention: rcx, rdx, r8, r9, then the stack
// above 32 bytes of shadow space; returns rax.
uint64_t CallGuest(Ctx& c, gaddr va, std::initializer_list<uint64_t> args);

// Dispatch for x64 guests (lifted.h declares it to x64 lifted code only).
void Dispatch(Ctx& c, uint64_t target, uint64_t va);

// Sets up the process (arena, image, PEB, heaps, command line) and runs
// the guest entry point on a new guest thread. exe_path is the host file
// to load (it need not be in game_dir, e.g. an unpacked copy). Returns the
// exit code.
int RunProcess(const GameConfig& game, const std::string& exe_path,
               const std::string& game_dir, const std::string& game_args = {});

// Creates the guest-side structures of a thread (TEB, TLS, stack) and
// initialises its Ctx. Does not start it.
Thread* CreateGuestThread(uint64_t stack_size);

// Per-user data directory: $XDG_DATA_HOME/<id>, else ~/.local/share/<id>
// (~/Library/Application Support/<id> on macOS) (settings, saves, the guest's C: drive, crash and hang reports).
std::string DataDir();
// Creates `path` and any missing parents (mkdir -p).
void MakeDirs(const std::string& path);
// A new report file name, e.g. ReportPath("crash") is
// DataDir()/crashes/crash-<time>-<pid>.txt; creates the directory.
std::string ReportPath(const char* kind);

// Runs host function fn on a new detached host thread bound to guest thread
// t (from CreateGuestThread), so fn may CallGuest(t->ctx, ...).
void StartServiceThread(Thread* t, std::function<void()> fn);
namespace hle {
// A game's say over Sleep/SleepEx: the milliseconds the guest asked for in,
// those to sleep out (e.g. none while a loading screen is up).
void SetSleepFilter(uint32_t (*filter)(uint32_t ms));
}  // namespace hle

}  // namespace recomp

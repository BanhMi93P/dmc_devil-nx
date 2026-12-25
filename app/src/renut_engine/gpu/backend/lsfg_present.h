#pragma once

#include <cstdint>
#include <string>

#if defined(RENUT_LSFG) && defined(PLUME_DEKO3D)
#include <deko3d.h>
namespace plume {
struct Deko3DSwapChain;
}
#endif

namespace renut::gpu::lsfg_present {

#if defined(RENUT_LSFG)
#if defined(PLUME_DEKO3D)
struct FrameImages {
  const DkImage *history[2] = {nullptr, nullptr};
  int drawn = -1;
  int kept = -1;
};

bool HistoryTargets(uint32_t width, uint32_t height, DkImageFormat swap_format);
bool DrawIntoHistoryNow();
bool DrawIntoSlotNow();
void BeforeDraw(uint32_t index);
void SubmitFrame(plume::Deko3DSwapChain *swap, const DkImage &real, const FrameImages &images);
#endif

uint32_t Planned(bool is_deko3d, uint32_t swap_images);
bool Active();
void Drain();
void Shutdown();
void KickPrepareIfNeeded();
std::string StatusText();
float ShownFps();
float RealFps();
#else
inline uint32_t Planned(bool, uint32_t) { return 0; }
inline bool Active() { return false; }
inline void Drain() {}
inline void Shutdown() {}
inline void KickPrepareIfNeeded() {}
inline std::string StatusText() { return "Unavailable"; }
inline float ShownFps() { return 0.0f; }
inline float RealFps() { return 0.0f; }
#endif

}  // namespace renut::gpu::lsfg_present

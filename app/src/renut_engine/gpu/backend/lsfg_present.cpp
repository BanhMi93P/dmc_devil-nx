// LSFG Frame Generation runtime for ReXGlue / reNut + plume_deko3d.
// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from renut_nx_ultimate_base / blacklight_reswitch / celosia-nx / StevensND/nfsmw-nx.
#include "renut_engine/gpu/backend/lsfg_present.h"

#if defined(RENUT_LSFG) && defined(PLUME_DEKO3D)

#include "renut_engine/gpu/backend/lsfg_order.h"
#include "renut_engine/gpu/banjo_renut_tuning.h"

#include <deko3d.h>
#include <fmt/format.h>
#include <lsfg/backend/binding.hpp>
#include <lsfg/backend/cache_load.hpp>
#include <lsfg/backend/layout.hpp>
#include <lsfg/backend/schedule.hpp>
#include <lsfg/common/cache_format.hpp>
#include <lsfg/common/cache_store.hpp>
#include <lsfg/common/dksh.hpp>
#include <lsfg/common/error.hpp>
#include <lsfg/common/image_graph.hpp>
#include <lsfg/common/prepare.hpp>
#include <lsfg/common/shader_set.hpp>
#include <plume_deko3d.h>
#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <switch.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

// Default ON (mode 1 = 30 -> 60): automatically activates ONLY when Lossless.dll or a prepared cache is detected.
// When neither is present, Planned() returns 0 with zero overhead and zero frame-rate clamping.
REXCVAR_DEFINE_INT32(renut_lsfg_mode, 1, "Renut",
                     "Frame generation (LSFG), one generated frame per real one: 1 the real frames held at 30 (60 "
                     "shown), 2 at 25 (50 shown), 3 at 20 (40 shown); 0 off. Auto-activates only when Lossless.dll or "
                     "a prepared shader cache is present")
    .range(0, 3);
REXCVAR_DEFINE_BOOL(renut_lsfg_performance, true, "Renut",
                    "LSFG's light (performance) network (recommended on Switch)");
REXCVAR_DEFINE_INT32(renut_lsfg_flow, 4, "Renut",
                     "LSFG's flow scale divisor (1, 2 or 4; recommended: 4)")
    .range(1, 4);
REXCVAR_DEFINE_INT32(renut_lsfg_dump, 0, "Renut",
                     "LSFG check: dump this many (prev, generated, real) frames into <port>/lsfgdump")
    .range(0, 10);
REXCVAR_DEFINE_STRING(renut_lsfg_folder, "sdmc:/config/lsfg", "Renut",
                      "LSFG's shared folder: checked for Cache/Deko3D/{Performance,Quality} and Lossless.dll")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(renut_lsfg_low_latency, true, "Renut",
                    "LSFG: hold real frames in renutFrameLimit (30/25/20) instead of queuing behind the present thread")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(renut_lsfg_max_height, 720, "Renut",
                     "Fallback max height when per-mode height is 0 (360-1080)")
    .range(360, 1080);
REXCVAR_DEFINE_INT32(renut_lsfg_height_handheld, 540, "Renut",
                     "LSFG, handheld: generated frame height in lines (360-1080; 0 = renut_lsfg_max_height)")
    .range(0, 1080);
REXCVAR_DEFINE_INT32(renut_lsfg_height_docked, 720, "Renut",
                     "LSFG, docked: generated frame height in lines (360-1080; 0 = renut_lsfg_max_height)")
    .range(0, 1080);
REXCVAR_DEFINE_BOOL(renut_lsfg_waves, true, "Renut",
                    "LSFG: wave-ordered compute dispatches (84 -> 41 barriers/frame, identical output)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(renut_lsfg_direct_out, true, "Renut",
                    "LSFG: last pass writes straight into the present display image")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(renut_lsfg_real_from_history, true, "Renut",
                    "LSFG: present thread reads the real frame directly from the generator's history image")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(renut_lsfg_scale_at_present, true, "Renut",
                    "LSFG: keep generated image at generator size until the present thread scales it into swapchain")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(renut_lsfg_draw_into_history, true, "Renut",
                    "LSFG: render scan-out directly into RGBA8 history images when generator matches display size")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(renut_lsfg_draw_into_slot, true, "Renut",
                    "LSFG: render scan-out into alternating kept targets when generator is smaller than display")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(renut_lsfg_blit_copies, true, "Renut",
                    "LSFG: use 2D engine unfiltered blit for same-size/format copies")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(renut_lsfg_profile, 0.0, "Renut",
                      "LSFG: GPU timing report interval in seconds (0 = off)")
    .range(0.0, 600.0)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(renut_lsfg_profile_passes, false, "Renut",
                    "With renut_lsfg_profile: timestamp every compute dispatch")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(renut_lsfg_check, 0.0, "Renut",
                      "LSFG: byte-for-byte check interval in seconds comparing optimised vs reference order (0 = off)")
    .range(0.0, 600.0)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace blur {
extern std::atomic<bool> g_renut_game_menu_open;
}
int BlurFrameCapNow();
extern std::atomic<int> g_renut_lsfg_hold_fps;

namespace renut::gpu::lsfg_present {
namespace {

namespace backend = ::lsfg::backend;
namespace graph = ::lsfg::graph;

constexpr uint32_t kDescriptorSize = sizeof(DkImageDescriptor);
static_assert(sizeof(DkImageDescriptor) == sizeof(DkSamplerDescriptor));
static_assert(backend::uniform_buffer_stride % DK_UNIFORM_BUF_ALIGNMENT == 0);
static_assert(backend::max_texture_slots <= DK_NUM_TEXTURE_BINDINGS);
static_assert(backend::max_storage_slots <= DK_NUM_IMAGE_BINDINGS);
constexpr uint64_t kMemoryBudget = 128ull * 1024 * 1024;
constexpr uint8_t kHazardRead = 1, kHazardWritten = 2;
constexpr uint32_t kSlices = 4, kSliceSize = 256 * 1024;

// ---------------------------------------------------------------------------------------------------------------------
// On-Switch auto-detection & shader cache preparation coordinator
// ---------------------------------------------------------------------------------------------------------------------
enum class PrepState : int {
  kUnchecked = 0,
  kNotInstalled = 1,
  kReadyDll = 2,
  kCompiling = 3,
  kReady = 4,
  kError = 5,
};

struct Prep {
  std::mutex mutex;
  std::atomic<int> state{int(PrepState::kUnchecked)};
  std::atomic<bool> checked_perf{true};
  std::atomic<int> done{0};
  std::atomic<int> total{25};
  std::atomic<bool> running{false};
  std::atomic<bool> shutting_down{false};
  std::atomic<bool> cache_dirty{false};
  std::string dll_path;
  std::string write_cache_dir;
  std::string last_error;
  bool not_installed_logged = false;
  bool compile_perf = true;
};
Prep g_prep;

std::atomic<float> g_shown_fps{0.0f};
std::atomic<float> g_real_fps{0.0f};

std::string PortFolder() {
  std::string p = rex::filesystem::GetExecutableFolder().generic_string();
  while (!p.empty() && (p.back() == '/' || p.back() == '\\'))
    p.pop_back();
  return p;
}

std::string SharedFolder() {
  std::string s = REXCVAR_GET(renut_lsfg_folder);
  while (!s.empty() && (s.back() == '/' || s.back() == '\\'))
    s.pop_back();
  return s;
}

bool FileExists(const std::string &path) {
  struct stat st{};
  return !path.empty() && ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool ReadFileBytes(const std::string &path, std::vector<uint8_t> &out) {
  out.clear();
  FILE *f = std::fopen(path.c_str(), "rb");
  if (!f)
    return false;
  if (std::fseek(f, 0, SEEK_END) != 0) {
    std::fclose(f);
    return false;
  }
  const long sz = std::ftell(f);
  if (sz <= 0 || std::fseek(f, 0, SEEK_SET) != 0) {
    std::fclose(f);
    return false;
  }
  out.resize(size_t(sz));
  const size_t got = std::fread(out.data(), 1, out.size(), f);
  std::fclose(f);
  if (got != out.size()) {
    out.clear();
    return false;
  }
  return true;
}

std::vector<std::string> CacheDirectories(bool performance) {
  const char *mode = performance ? "/Performance" : "/Quality";
  std::vector<std::string> dirs;
  const std::string port = PortFolder();
  dirs.push_back(port + "/lsfg/Cache/Deko3D" + mode);
  dirs.push_back(port + "/lsfg/Cache" + mode);
  const std::string shared = SharedFolder();
  if (!shared.empty())
    dirs.push_back(shared + "/Cache/Deko3D" + mode);
  return dirs;
}

bool FindReadableCache(bool performance, std::string &out_dir) {
  for (const std::string &dir : CacheDirectories(performance)) {
    if (FileExists(dir + "/manifest.bin")) {
      out_dir = dir;
      return true;
    }
  }
  return false;
}

bool FindLosslessDll(std::string &out_dll, std::string &out_cache_root) {
  const std::string port = PortFolder();
  const std::string port_dll = port + "/lsfg/Lossless.dll";
  if (FileExists(port_dll)) {
    out_dll = port_dll;
    out_cache_root = port + "/lsfg/Cache/Deko3D";
    return true;
  }
  const std::string shared = SharedFolder();
  if (!shared.empty()) {
    const std::string shared_dll = shared + "/Lossless.dll";
    if (FileExists(shared_dll)) {
      out_dll = shared_dll;
      out_cache_root = shared + "/Cache/Deko3D";
      return true;
    }
  }
  return false;
}

void PrepareWorker() {
  std::string dll_path, write_dir;
  bool perf = true;
  {
    std::lock_guard lock(g_prep.mutex);
    dll_path = g_prep.dll_path;
    write_dir = g_prep.write_cache_dir;
    perf = g_prep.compile_perf;
  }
  g_prep.done.store(0, std::memory_order_relaxed);
  g_prep.total.store(25, std::memory_order_relaxed);
  g_prep.state.store(int(PrepState::kCompiling), std::memory_order_release);
  REXLOG_INFO("[lsfg] on-Switch compile start: {} -> {} ({})", dll_path, write_dir,
              perf ? "Performance" : "Quality");

  const uint64_t t0 = armTicksToNs(armGetSystemTick());
  std::vector<uint8_t> dll_bytes;
  if (!ReadFileBytes(dll_path, dll_bytes)) {
    std::lock_guard lock(g_prep.mutex);
    g_prep.last_error = "Failed to read Lossless.dll";
    g_prep.state.store(int(PrepState::kError), std::memory_order_release);
    g_prep.running.store(false, std::memory_order_release);
    REXLOG_WARN("[lsfg] failed to read {}", dll_path);
    return;
  }

  const int flow_cfg = REXCVAR_GET(renut_lsfg_flow);
  ::lsfg::prepare::Options opts{};
  opts.precision = ::lsfg::shaders::Precision::high;
  opts.graph.performance = perf;
  opts.graph.hdr = false;
  opts.graph.generated_frames = 1;
  opts.graph.flow_numerator = 1;
  opts.graph.flow_denominator = flow_cfg >= 3 ? 4u : flow_cfg >= 2 ? 2u : 1u;
  opts.translation.glsl_version = 450;
  opts.translation.unformatted_storage_image_format = ::lsfg::spirv::ImageFormat::rgba8;

  ::lsfg::prepare::Result res;
  const auto rc = ::lsfg::prepare::run(
      std::span<const std::uint8_t>(dll_bytes.data(), dll_bytes.size()), opts, res,
      [](const ::lsfg::prepare::ModuleReport &rep) {
        const int n = g_prep.done.fetch_add(1, std::memory_order_relaxed) + 1;
        REXLOG_INFO("[lsfg] compiled {}/{} {} ({} B, gprs={}, scratch={})", n,
                    g_prep.total.load(std::memory_order_relaxed), rep.name, rep.dksh_bytes, rep.registers,
                    rep.scratch_bytes);
      });
  if (!::lsfg::succeeded(rc)) {
    std::lock_guard lock(g_prep.mutex);
    g_prep.last_error = std::string("Compile failed: ") + std::string(::lsfg::error_name(rc));
    g_prep.state.store(int(PrepState::kError), std::memory_order_release);
    g_prep.running.store(false, std::memory_order_release);
    REXLOG_WARN("[lsfg] prepare failed: {}", ::lsfg::error_name(rc));
    return;
  }

  std::error_code ec;
  std::filesystem::create_directories(write_dir, ec);
  const auto wrc = ::lsfg::cache::write(write_dir, res.contents);
  fsdevCommitDevice("sdmc");
  if (!::lsfg::succeeded(wrc)) {
    std::lock_guard lock(g_prep.mutex);
    g_prep.last_error = std::string("Cache write failed: ") + std::string(::lsfg::error_name(wrc));
    g_prep.state.store(int(PrepState::kError), std::memory_order_release);
    g_prep.running.store(false, std::memory_order_release);
    REXLOG_WARN("[lsfg] cache write failed: {} ({})", ::lsfg::error_name(wrc), write_dir);
    return;
  }

  const double sec = double(armTicksToNs(armGetSystemTick()) - t0) / 1e9;
  {
    std::lock_guard lock(g_prep.mutex);
    g_prep.last_error.clear();
    g_prep.checked_perf.store(perf, std::memory_order_release);
    g_prep.cache_dirty.store(true, std::memory_order_release);
    g_prep.state.store(int(PrepState::kReady), std::memory_order_release);
    g_prep.running.store(false, std::memory_order_release);
  }
  REXLOG_INFO("[lsfg] compile OK in {:.1f} s: {} modules written to {}", sec, res.modules.size(), write_dir);
}

uint32_t GeneratorMaxHeight() {
  const bool docked = banjo::renut_gpu::ConsoleModeDocked();
  int lines = docked ? REXCVAR_GET(renut_lsfg_height_docked) : REXCVAR_GET(renut_lsfg_height_handheld);
  if (lines < 360 || lines > 1080)
    lines = REXCVAR_GET(renut_lsfg_max_height);
  return uint32_t(std::clamp(lines, 360, 1080));
}

[[noreturn]] void Fail(const std::string &why) { throw std::runtime_error(why); }
std::string Name(::lsfg::ErrorCode code) { return std::string(::lsfg::error_name(code)); }
uint32_t AlignUp(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

struct Block {
  DkMemBlock block = nullptr;
  Block() = default;
  Block(DkDevice dev, uint32_t size, uint32_t flags) {
    DkMemBlockMaker m;
    dkMemBlockMakerDefaults(&m, dev, AlignUp(std::max<uint32_t>(size, 1), DK_MEMBLOCK_ALIGNMENT));
    m.flags = flags;
    block = dkMemBlockCreate(&m);
    if (!block)
      Fail("out of memory");
  }
  ~Block() {
    if (block)
      dkMemBlockDestroy(block);
  }
  Block(const Block &) = delete;
  Block &operator=(const Block &) = delete;
  void *cpu() const { return dkMemBlockGetCpuAddr(block); }
  DkGpuAddr gpu() const { return dkMemBlockGetGpuAddr(block); }
};

DkImageFormat FormatOf(graph::Format format) {
  switch (format) {
    case graph::Format::rgba8: return DkImageFormat_RGBA8_Unorm;
    case graph::Format::r8: return DkImageFormat_R8_Unorm;
    case graph::Format::rgba16f: return DkImageFormat_RGBA16_Float;
  }
  return DkImageFormat_None;
}

void DescribeSampler(uint32_t index, DkSampler *sampler) {
  dkSamplerDefaults(sampler);
  sampler->minFilter = DkFilter_Linear;
  sampler->magFilter = DkFilter_Linear;
  sampler->mipFilter = DkMipFilter_Linear;
  const bool edge = index == uint32_t(graph::Sampler::edge) || index == backend::introduced_sampler;
  for (DkWrapMode &mode : sampler->wrapMode)
    mode = edge ? DkWrapMode_ClampToEdge : DkWrapMode_ClampToBorder;
  if (index == uint32_t(graph::Sampler::border_white))
    for (auto &channel : sampler->borderColor)
      channel.value_f = 1.0f;
}

struct OwnImage {
  std::unique_ptr<Block> memory;
  DkImageLayout layout{};
  DkImage image{};
  uint32_t w = 0, h = 0;
  OwnImage(DkDevice dev, uint32_t width, uint32_t height, DkImageFormat format = DkImageFormat_RGBA8_Unorm)
      : w(width), h(height) {
    DkImageLayoutMaker m;
    dkImageLayoutMakerDefaults(&m, dev);
    m.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine |
              (format == DkImageFormat_RGBA8_Unorm ? uint32_t(DkImageFlags_UsageLoadStore) : 0u);
    m.format = format;
    m.dimensions[0] = width;
    m.dimensions[1] = height;
    dkImageLayoutInitialize(&layout, &m);
    memory = std::make_unique<Block>(dev, uint32_t(dkImageLayoutGetSize(&layout)),
                                     DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image | DkMemBlockFlags_ZeroFillInit);
    dkImageInitialize(&image, &layout, memory->block, 0);
  }
};

void ProfPassMark(DkCmdBuf cmd, uint32_t chain_slot);

class FrameGen {
 public:
  struct Options {
    bool waves = false;
    int direct_slot = -1;
    bool pass_marks = false;
  };
  static constexpr uint32_t kOutputs = 2;

  FrameGen(DkDevice dev, uint32_t width, uint32_t height, uint32_t flow, bool performance, uint32_t generated_frames)
      : device_(dev), w_(width), h_(height) {
    config_.performance = performance;
    config_.generated_frames = std::clamp(generated_frames, 1u, graph::max_generated_frames);
    config_.flow_numerator = 1;
    config_.flow_denominator = flow >= 3 ? 4u : flow >= 2 ? 2u : 1u;

    auto code = ::lsfg::ErrorCode{};
    std::string tried;
    bool read = false;
    for (const std::string &dir : CacheDirectories(performance)) {
      code = ::lsfg::cache::read(dir.c_str(), cache_);
      if (::lsfg::succeeded(code)) {
        REXLOG_INFO("[lsfg] shader cache from {}", dir);
        read = true;
        break;
      }
      tried += (tried.empty() ? "" : ", ") + dir;
    }
    if (!read)
      Fail("shader cache not readable (" + Name(code) + "): tried " + tried);
    // Use the prepared cache's flow settings if the user changed flow later (or validate matching graph).
    if (const auto brc = graph::build(config_, cache_.graph); !::lsfg::succeeded(brc))
      Fail("no chain for this configuration (" + Name(brc) + ")");
    ::lsfg::cache::describe(cache_.header, cache_.graph);
    {
      std::vector<::lsfg::cache::PassEntry> passes;
      std::vector<::lsfg::cache::SlotEntry> slots;
      for (const auto &pass : cache_.passes) {
        auto entry = pass.entry;
        entry.slot_first = uint32_t(slots.size());
        passes.push_back(entry);
        slots.insert(slots.end(), pass.slots.begin(), pass.slots.end());
      }
      if (const auto vrc = ::lsfg::cache::validate(cache_.header, passes, slots, cache_.graph); !::lsfg::succeeded(vrc))
        Fail("the prepared shaders do not fit this configuration (" + Name(vrc) + ")");
    }
    if (const auto src = backend::schedule(cache_.graph, schedule_); !::lsfg::succeeded(src))
      Fail("the chain cannot be scheduled (" + Name(src) + ")");
    if (schedule_.cycle == 0)
      Fail("an empty schedule");

    {
      std::vector<uint32_t> offsets;
      backend::Arena arena;
      for (const auto &pass : cache_.passes) {
        ::lsfg::dksh::FileHeader header;
        std::memcpy(&header, pass.dksh.data(), sizeof(header));
        offsets.push_back(arena.place(header.code_size, DK_SHADER_CODE_ALIGNMENT));
      }
      (void)arena.place(DK_SHADER_CODE_UNUSABLE_SIZE, 1);
      if (arena.overflowed())
        Fail("its shaders do not fit in one code block");
      code_ = std::make_unique<Block>(device_, uint32_t(arena.block_size()),
                                      DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code);
      auto *bytes = static_cast<uint8_t *>(code_->cpu());
      shaders_.assign(cache_.passes.size(), DkShader{});
      for (size_t i = 0; i < cache_.passes.size(); ++i) {
        const auto &pass = cache_.passes[i];
        ::lsfg::dksh::FileHeader header;
        std::memcpy(&header, pass.dksh.data(), sizeof(header));
        std::memcpy(bytes + offsets[i], pass.dksh.data() + header.control_size, header.code_size);
        DkShaderMaker maker;
        dkShaderMakerDefaults(&maker, code_->block, offsets[i]);
        maker.control = pass.dksh.data();
        dkShaderInitialize(&shaders_[i], &maker);
        ::lsfg::dksh::ComputeProgram program;
        if (::lsfg::succeeded(::lsfg::dksh::validate(
                std::span<const std::uint8_t>(pass.dksh.data(), pass.dksh.size()), program)))
          max_scratch_ = std::max(max_scratch_, program.per_warp_scratch_bytes);
        if (!dkShaderIsValid(&shaders_[i]))
          Fail("one of its shaders would not load");
      }
    }

    if (max_scratch_ > (64u << 10))
      Fail("its shaders need " + std::to_string(max_scratch_) + " bytes of scratch a warp, the queue has 65536");
    const backend::Request request{
        .config = config_,
        .precision = ::lsfg::cache::Precision::high,
        .output = {width, height},
        .memory_budget_bytes = kMemoryBudget,
    };
    backend::Rejection why;
    if (!backend::accept(cache_, request, plan_, why))
      Fail("the chain cannot run at " + std::to_string(width) + "x" + std::to_string(height) + " (" +
           std::string(why.reason) + ")");
    if (const auto drc = backend::describe(cache_.graph, layout_); !::lsfg::succeeded(drc))
      Fail("its descriptors cannot be laid out (" + Name(drc) + ")");
    for (uint32_t d = 0; d < cache_.graph.dispatches.size(); ++d)
      for (uint32_t phase = 0; phase < cache_.graph.dispatches[d].variant_count; ++phase) {
        backend::DispatchBinding binding;
        if (const auto brc = backend::bind(cache_, plan_, layout_, d, phase, binding); !::lsfg::succeeded(brc))
          Fail("dispatch " + std::to_string(d) + " cannot be bound (" + Name(brc) + ")");
      }

    const size_t count = plan_.images.size();
    std::vector<DkImageLayout> layouts(count);
    std::vector<uint32_t> offsets(count, 0);
    std::vector<bool> owned(count, false);
    images_.assign(count, DkImage{});
    chain_.assign(count, nullptr);
    backend::Arena arena;
    for (uint32_t i = 0; i < count; ++i) {
      const auto &image = plan_.images[i];
      if (image.role == graph::ImageRole::history || image.role == graph::ImageRole::generated) {
        auto made = std::make_unique<OwnImage>(device_, image.extent.width, image.extent.height);
        chain_[i] = &made->image;
        if (image.role == graph::ImageRole::history) {
          if (i >= graph::history_image_count)
            Fail("a history image out of place");
          history_[i] = std::move(made);
        } else {
          if (i != graph::history_image_count + generated_.size())
            Fail("a generated image out of place");
          generated_.push_back(std::move(made));
        }
        continue;
      }
      DkImageLayoutMaker maker;
      dkImageLayoutMakerDefaults(&maker, device_);
      maker.flags = DkImageFlags_UsageLoadStore | (image.extent.height <= 8 ? DkImageFlags_CustomTileSize : 0u);
      maker.tileSize = DkTileSize_OneGob;
      maker.format = FormatOf(image.format);
      maker.dimensions[0] = image.extent.width;
      maker.dimensions[1] = image.extent.height;
      dkImageLayoutInitialize(&layouts[i], &maker);
      offsets[i] = arena.place(dkImageLayoutGetSize(&layouts[i]), dkImageLayoutGetAlignment(&layouts[i]));
      owned[i] = true;
    }
    if (!history_[0] || !history_[1] || generated_.size() != config_.generated_frames)
      Fail("unexpected history / output images");
    if (arena.overflowed())
      Fail("its images do not fit in one memory block");
    image_memory_ = std::make_unique<Block>(device_, uint32_t(arena.block_size()),
                                            DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image | DkMemBlockFlags_ZeroFillInit);
    for (uint32_t i = 0; i < count; ++i)
      if (owned[i]) {
        dkImageInitialize(&images_[i], &layouts[i], image_memory_->block, offsets[i]);
        chain_[i] = &images_[i];
      }

    image_descriptors_ = layout_.image_descriptors;
    image_set_ = std::make_unique<Block>(device_, (image_descriptors_ + kOutputs) * kDescriptorSize,
                                         DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    std::memset(image_set_->cpu(), 0, size_t(image_descriptors_ + kOutputs) * kDescriptorSize);
    sampler_set_ = std::make_unique<Block>(device_, backend::sampler_descriptor_count * kDescriptorSize,
                                           DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    auto *table = static_cast<uint8_t *>(image_set_->cpu());
    for (uint32_t i = 0; i < layout_.images.size(); ++i) {
      const auto &entry = layout_.images[i];
      if (i >= chain_.size() || !chain_[i])
        continue;
      DkImageView view;
      dkImageViewDefaults(&view, chain_[i]);
      if (entry.sampled != backend::no_descriptor)
        dkImageDescriptorInitialize(reinterpret_cast<DkImageDescriptor *>(table + entry.sampled * kDescriptorSize), &view,
                                    false, false);
      if (entry.storage != backend::no_descriptor)
        dkImageDescriptorInitialize(reinterpret_cast<DkImageDescriptor *>(table + entry.storage * kDescriptorSize), &view,
                                    true, false);
    }
    auto *samplers = static_cast<uint8_t *>(sampler_set_->cpu());
    for (uint32_t i = 0; i < backend::sampler_descriptor_count; ++i) {
      DkSampler sampler;
      DescribeSampler(i, &sampler);
      dkSamplerDescriptorInitialize(reinterpret_cast<DkSamplerDescriptor *>(samplers + i * kDescriptorSize), &sampler);
    }
    if (plan_.uniform_buffers) {
      uniforms_ = std::make_unique<Block>(device_, plan_.uniform_buffers * backend::uniform_buffer_stride,
                                          DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
      auto *u = static_cast<uint8_t *>(uniforms_->cpu());
      for (uint32_t i = 0; i < plan_.uniform_buffers; ++i) {
        const graph::ConstantBuffer contents = graph::constant_buffer(i, config_);
        std::memcpy(u + i * backend::uniform_buffer_stride, &contents, sizeof(contents));
      }
    }
    hazards_.assign(cache_.graph.images.size(), 0);
    hazard_images_.reserve(cache_.graph.images.size());
    uint32_t waits_plain = 0, waits_waves = 0;
    waves_.assign(schedule_.cycle, {});
    for (uint32_t phase = 0; phase < schedule_.cycle; ++phase) {
      std::vector<lsfg_order::Step> plain;
      if (!lsfg_order::Waves(cache_.graph, phase, waves_[phase]) ||
          !lsfg_order::SameResult(cache_.graph, phase, waves_[phase]) ||
          !lsfg_order::GraphOrder(cache_.graph, phase, plain) ||
          lsfg_order::Waits(waves_[phase]) > lsfg_order::Waits(plain)) {
        REXLOG_WARN("[lsfg] phase {}: waves check failed, using graph order", phase);
        waves_.clear();
        break;
      }
      waits_plain = std::max(waits_plain, lsfg_order::Waits(plain));
      waits_waves = std::max(waits_waves, lsfg_order::Waits(waves_[phase]));
    }
    REXLOG_INFO("[lsfg] ready {}x{} {} flow 1/{} x{}: {} passes, {} dispatches, cycle {}, warmup {}, {:.1f} MiB own, "
                "scratch {}; waits: {} -> {}",
                width, height, performance ? "performance" : "quality", config_.flow_denominator,
                config_.generated_frames + 1, cache_.passes.size(), cache_.graph.dispatches.size(), schedule_.cycle,
                schedule_.warmup_frames, double(arena.used()) / 1048576.0, max_scratch_, waits_plain,
                waves_.empty() ? std::string("no waves") : std::to_string(waits_waves) + " waves");
  }

  const DkImage &Input() const { return History(phase_); }
  uint32_t InputIndex() const { return phase_ % graph::history_image_count; }
  bool SetHistory(const DkImage *a, const DkImage *b, uint32_t width, uint32_t height) {
    if (!a || !b || a == b || width != w_ || height != h_ || schedule_.cycle % graph::history_image_count != 0)
      return false;
    const DkImage *images[graph::history_image_count] = {a, b};
    auto *table = static_cast<uint8_t *>(image_set_->cpu());
    for (uint32_t i = 0; i < graph::history_image_count; ++i) {
      if (i >= layout_.images.size() || layout_.images[i].sampled == backend::no_descriptor ||
          layout_.images[i].storage != backend::no_descriptor)
        return false;
    }
    for (uint32_t i = 0; i < graph::history_image_count; ++i) {
      DkImageView view;
      dkImageViewDefaults(&view, images[i]);
      dkImageDescriptorInitialize(
          reinterpret_cast<DkImageDescriptor *>(table + layout_.images[i].sampled * kDescriptorSize), &view, false, false);
      external_[i] = images[i];
      chain_[i] = images[i];
      history_[i].reset();
    }
    Reset();
    return true;
  }
  bool HasHistory(const DkImage *a, const DkImage *b) const { return external_[0] == a && external_[1] == b; }
  bool ExternalHistory() const { return external_[0] != nullptr; }
  void AlignInput(uint32_t index) {
    if (InputIndex() != index % graph::history_image_count && schedule_.cycle % graph::history_image_count == 0) {
      phase_ = (phase_ + 1) % schedule_.cycle;
      Reset();
    }
  }
  bool HasWaves() const { return !waves_.empty(); }
  bool SetOutputs(const DkImage *a, const DkImage *b, uint32_t width, uint32_t height, DkImageFormat format) {
    outputs_ = false;
    if (!a || !b || width != w_ || height != h_ || format != DkImageFormat_RGBA8_Unorm || generated_.size() != 1)
      return false;
    auto *table = static_cast<uint8_t *>(image_set_->cpu());
    const DkImage *images[kOutputs] = {a, b};
    for (uint32_t i = 0; i < kOutputs; ++i) {
      DkImageView view;
      dkImageViewDefaults(&view, images[i]);
      dkImageDescriptorInitialize(
          reinterpret_cast<DkImageDescriptor *>(table + (image_descriptors_ + i) * kDescriptorSize), &view, true, false);
    }
    outputs_ = true;
    return true;
  }
  bool DirectOutputs() const { return outputs_; }
  const DkImage &History(uint32_t i) const {
    const uint32_t index = i % graph::history_image_count;
    return external_[index] ? *external_[index] : history_[index]->image;
  }
  uint32_t Phase() const { return phase_; }
  const DkImage &Generated(uint32_t i) const { return generated_.at(i)->image; }
  uint32_t GeneratedCount() const { return uint32_t(generated_.size()); }
  uint32_t width() const { return w_; }
  uint32_t height() const { return h_; }
  uint32_t flow() const { return config_.flow_denominator; }
  bool performance() const { return config_.performance; }
  void Reset() { frames_since_reset_ = 0; }
  bool Ready() const { return frames_since_reset_ > schedule_.warmup_frames; }

  void Begin(DkCmdBuf cmd) {
    dkCmdBufBindImageDescriptorSet(cmd, image_set_->gpu(), image_descriptors_ + kOutputs);
    dkCmdBufBindSamplerDescriptorSet(cmd, sampler_set_->gpu(), backend::sampler_descriptor_count);
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
    for (const uint32_t image : hazard_images_)
      hazards_[image] = 0;
    hazard_images_.clear();
  }
  void Dispatches(DkCmdBuf cmd, uint32_t phase, const Options &options) {
    const int direct = options.direct_slot >= 0 && options.direct_slot < int(kOutputs) && outputs_ ? options.direct_slot : -1;
    if (options.waves && phase < waves_.size() && waves_[phase].size() == cache_.graph.dispatches.size()) {
      for (const lsfg_order::Step &step : waves_[phase]) {
        if (step.wait)
          dkCmdBufBarrier(cmd, DkBarrier_Primitives, step.invalidate ? uint32_t(DkInvalidateFlags_Image) : 0u);
        backend::DispatchBinding binding;
        Bind(step.dispatch, phase, binding);
        Emit(cmd, binding, direct);
        if (options.pass_marks)
          ProfPassMark(cmd, cache_.graph.dispatches[step.dispatch].slot);
      }
      return;
    }
    for (uint32_t d = 0; d < cache_.graph.dispatches.size(); ++d) {
      Record(cmd, d, phase, direct);
      if (options.pass_marks)
        ProfPassMark(cmd, cache_.graph.dispatches[d].slot);
    }
  }
  void End(DkCmdBuf cmd) {
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
  }
  bool Advance() {
    phase_ = (phase_ + 1) % schedule_.cycle;
    ++frames_since_reset_;
    return Ready();
  }

 private:
  DkDevice device_;
  uint32_t w_, h_;
  graph::Config config_;
  ::lsfg::cache::Loaded cache_;
  backend::Schedule schedule_;
  backend::Plan plan_;
  backend::DescriptorLayout layout_;
  std::unique_ptr<Block> code_, image_memory_, image_set_, sampler_set_, uniforms_;
  std::vector<DkShader> shaders_;
  std::vector<DkImage> images_;
  std::vector<const DkImage *> chain_;
  std::array<std::unique_ptr<OwnImage>, 2> history_;
  std::array<const DkImage *, 2> external_{nullptr, nullptr};
  std::vector<std::unique_ptr<OwnImage>> generated_;
  std::vector<uint8_t> hazards_;
  std::vector<uint32_t> hazard_images_;
  uint32_t image_descriptors_ = 0, phase_ = 0, frames_since_reset_ = 0;
  uint32_t max_scratch_ = 0;
  std::vector<std::vector<lsfg_order::Step>> waves_;
  bool outputs_ = false;

  void Barrier(DkCmdBuf cmd, uint32_t invalidate) {
    dkCmdBufBarrier(cmd, DkBarrier_Primitives, invalidate);
    for (const uint32_t image : hazard_images_)
      hazards_[image] = 0;
    hazard_images_.clear();
  }
  void Mark(uint32_t image, uint8_t hazard) {
    if (hazards_[image] == 0)
      hazard_images_.push_back(image);
    hazards_[image] |= hazard;
  }
  void Bind(uint32_t dispatch, uint32_t phase, backend::DispatchBinding &binding) {
    if (const auto code = backend::bind(cache_, plan_, layout_, dispatch, phase, binding); !::lsfg::succeeded(code))
      Fail("dispatch " + std::to_string(dispatch) + " cannot be bound (" + Name(code) + ")");
  }
  void Record(DkCmdBuf cmd, uint32_t dispatch, uint32_t phase, int direct) {
    backend::DispatchBinding binding;
    Bind(dispatch, phase, binding);
    bool wait = false;
    uint32_t invalidate = 0;
    for (uint32_t i = 0; i < binding.texture_count; ++i)
      if (hazards_[binding.textures[i].image] & kHazardWritten) {
        wait = true;
        invalidate |= DkInvalidateFlags_Image;
      }
    for (uint32_t i = 0; i < binding.storage_count; ++i)
      if (hazards_[binding.storages[i].image] != 0)
        wait = true;
    if (wait)
      Barrier(cmd, invalidate);
    for (uint32_t i = 0; i < binding.texture_count; ++i)
      Mark(binding.textures[i].image, kHazardRead);
    for (uint32_t i = 0; i < binding.storage_count; ++i)
      Mark(binding.storages[i].image, kHazardWritten);
    Emit(cmd, binding, direct);
  }
  void Emit(DkCmdBuf cmd, const backend::DispatchBinding &binding, int direct) {
    const DkShader *shader = &shaders_[binding.pass];
    dkCmdBufBindShaders(cmd, DkStageFlag_Compute, &shader, 1);
    std::array<DkResHandle, backend::max_texture_slots> textures{};
    uint32_t texture_slots = 0;
    for (uint32_t i = 0; i < binding.texture_count; ++i) {
      const auto &t = binding.textures[i];
      textures[t.slot] = dkMakeTextureHandle(t.descriptor, t.sampler);
      texture_slots = std::max(texture_slots, t.slot + 1);
    }
    if (texture_slots)
      dkCmdBufBindTextures(cmd, DkStage_Compute, 0, textures.data(), texture_slots);
    std::array<DkResHandle, backend::max_storage_slots> storages{};
    uint32_t storage_slots = 0;
    for (uint32_t i = 0; i < binding.storage_count; ++i) {
      const auto &st = binding.storages[i];
      const bool out = direct >= 0 && st.image == graph::history_image_count;
      storages[st.slot] = dkMakeImageHandle(out ? image_descriptors_ + uint32_t(direct) : st.descriptor);
      storage_slots = std::max(storage_slots, st.slot + 1);
    }
    if (storage_slots)
      dkCmdBufBindImages(cmd, DkStage_Compute, 0, storages.data(), storage_slots);
    if (binding.uniform_slot != backend::no_slot)
      dkCmdBufBindUniformBuffer(cmd, DkStage_Compute, binding.uniform_slot,
                                uniforms_->gpu() + binding.uniform_buffer * backend::uniform_buffer_stride,
                                backend::uniform_buffer_stride);
    dkCmdBufDispatchCompute(cmd, binding.groups_x, binding.groups_y, 1);
  }
};

struct Job {
  uint32_t k = 0;
  uint32_t gens = 0;
  int interval_gen = 1, interval_real = 1;
  double step_ns = 0;
  bool hold = false;
  const DkImage *real = nullptr;
  bool real_blit = false, gen_blit = false;
  const DkImage *gen = nullptr;
  uint32_t gen_w = 0, gen_h = 0;
  uint8_t bin = 0;
};
constexpr uint32_t kMaxGens = 1;
constexpr uint32_t kKeptFirst = 2;

constexpr uint32_t kProfMarks = 160;
enum : uint8_t { kProfStart, kProfRealCopy, kProfIn, kProfChain, kProfOut, kProfPass0 };
constexpr uint32_t kProfLabels = kProfPass0 + 32;
constexpr int kAbWaves = 640, kAbDirectOut = 641, kAbRealFromHistory = 642, kAbScaleAtPresent = 649,
              kAbDrawIntoHistory = 650, kAbDrawIntoSlot = 652, kAbBlitCopies = 653;
constexpr int kAbTargets[] = {kAbWaves,           kAbDirectOut,    kAbRealFromHistory, kAbScaleAtPresent,
                              kAbDrawIntoHistory, kAbDrawIntoSlot, kAbBlitCopies};
constexpr uint32_t kProfBins = 1 + uint32_t(std::size(kAbTargets));
struct Prof {
  std::unique_ptr<Block> block;
  uint32_t slice = 0, count[kSlices]{};
  uint8_t labels[kSlices][kProfMarks]{};
  uint8_t bin[kSlices]{};
  bool live[kSlices]{}, skip[kSlices]{};
  uint64_t ns[kProfLabels]{}, calls[kProfLabels]{}, frames = 0, bad = 0;
  uint64_t bin_ns[kProfBins]{}, bin_frames[kProfBins]{};
  uint64_t present_ns[2]{}, present_n[2]{};
  uint64_t bin_present_ns[kProfBins]{}, bin_present_jobs[kProfBins]{};
  uint64_t report_ns = 0;
};

struct State {
  DkDevice device = nullptr;
  DkQueue queue = nullptr;
  DkCmdBuf cmd = nullptr;
  std::unique_ptr<Block> commands;
  DkFence fences[kSlices]{};
  bool fence_used[kSlices]{};
  uint32_t slice = 0;
  std::unique_ptr<FrameGen> gen;
  uint32_t failed_key = 0;
  uint64_t last_ns = 0;
  double real_ema_ns = 0;
  uint64_t real = 0, shown = 0, report_ns = 0;
  std::unique_ptr<Block> dump;
  uint32_t dump_w = 0, dump_h = 0;
  std::unique_ptr<OwnImage> disp_real[2], disp_gen[2][kMaxGens];
  std::unique_ptr<OwnImage> disp_full[2];
  uint32_t disp_gen_w = 0, disp_gen_h = 0;
  DkImageFormat disp_format = DkImageFormat_None;
  DkFence ready[2]{};
  DkFence done[2]{};
  bool done_used[2]{};
  uint32_t next_k = 0;
  DkImageFormat disp_gen_format = DkImageFormat_None;
  uint32_t disp_w = 0, disp_h = 0;
  int real_from[2] = {-1, -1};
  bool history_refused = false;
  Prof prof;
  std::unique_ptr<Block> check;
  uint64_t check_bytes = 0, next_check_ns = 0, checks = 0, check_failures = 0;
  plume::Deko3DSwapChain *swap = nullptr;
  DkQueue present_queue = nullptr;
  DkCmdBuf present_cmd = nullptr;
  std::unique_ptr<Block> present_commands;
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<Job> jobs;
  bool busy[2]{};
  bool active = false;
  bool stop_worker = false;
  bool worker_started = false;
  bool worker_done = false;
  int interval_now = 1;
};
State g_state;

uint64_t NowNs() { return armTicksToNs(armGetSystemTick()); }

DkGpuAddr ProfAddr(const Prof &p, uint32_t index) { return p.block->gpu() + uint64_t(index) * 16; }
volatile uint64_t *ProfReport(const Prof &p, uint32_t index) {
  return static_cast<volatile uint64_t *>(p.block->cpu()) + size_t(index) * 2;
}
void ProfBegin(uint32_t slice, uint8_t bin) {
  Prof &p = g_state.prof;
  if (!p.block)
    return;
  p.slice = slice;
  p.count[slice] = 0;
  p.bin[slice] = bin;
  p.live[slice] = true;
  p.skip[slice] = false;
  for (uint32_t m = 0; m < kProfMarks; ++m)
    ProfReport(p, slice * kProfMarks + m)[1] = 0;
}
void ProfMark(DkCmdBuf cmd, uint8_t label) {
  Prof &p = g_state.prof;
  if (!p.block || !p.live[p.slice] || p.count[p.slice] >= kProfMarks || label >= kProfLabels)
    return;
  uint32_t &n = p.count[p.slice];
  dkCmdBufReportCounter(cmd, DkCounter_Timestamp, ProfAddr(p, p.slice * kProfMarks + n));
  p.labels[p.slice][n++] = label;
}
void ProfPassMark(DkCmdBuf cmd, uint32_t chain_slot) {
  Prof &p = g_state.prof;
  if (!p.block || !p.live[p.slice] || p.count[p.slice] + 8 >= kProfMarks)
    return;
  dkCmdBufBarrier(cmd, DkBarrier_Primitives, 0);
  ProfMark(cmd, uint8_t(kProfPass0 + std::min<uint32_t>(chain_slot, kProfLabels - kProfPass0 - 1)));
}
void ProfCollect(uint32_t slice) {
  Prof &p = g_state.prof;
  if (!p.block || !p.live[slice])
    return;
  p.live[slice] = false;
  const uint32_t n = p.count[slice];
  if (p.skip[slice] || n < 2)
    return;
  uint64_t ts[kProfMarks];
  for (uint32_t m = 0; m < n; ++m) {
    ts[m] = ProfReport(p, slice * kProfMarks + m)[1];
    if (ts[m] == 0 || (m && ts[m] < ts[m - 1])) {
      ++p.bad;
      return;
    }
  }
  for (uint32_t m = 1; m < n; ++m) {
    p.ns[p.labels[slice][m]] += dkTimestampToNs(ts[m] - ts[m - 1]);
    ++p.calls[p.labels[slice][m]];
  }
  ++p.frames;
  const uint8_t bin = p.bin[slice] < kProfBins ? p.bin[slice] : 0;
  p.bin_ns[bin] += dkTimestampToNs(ts[n - 1] - ts[0]);
  ++p.bin_frames[bin];
}
uint8_t ProfBin(int ab) {
  for (uint32_t i = 0; i < std::size(kAbTargets); ++i)
    if (ab == kAbTargets[i])
      return uint8_t(1 + i);
  return 0;
}
void ProfReportLines(uint64_t now) {
  State &st = g_state;
  Prof &p = st.prof;
  uint64_t present_ns[2], present_n[2];
  {
    std::lock_guard lock(st.mutex);
    for (int j = 0; j < 2; ++j) {
      present_ns[j] = p.present_ns[j];
      present_n[j] = p.present_n[j];
      p.present_ns[j] = p.present_n[j] = 0;
    }
  }
  if (p.frames) {
    const double f = 1e6 * double(p.frames);
    double chain = double(p.ns[kProfChain]), total = 0;
    for (uint32_t l = kProfPass0; l < kProfLabels; ++l)
      chain += double(p.ns[l]);
    for (uint32_t l = 0; l < kProfLabels; ++l)
      total += double(p.ns[l]);
    const double gen_copy = present_n[0] ? double(present_ns[0]) / (1e6 * double(present_n[0])) : 0.0;
    const double real_copy = present_n[1] ? double(present_ns[1]) / (1e6 * double(present_n[1])) : 0.0;
    REXLOG_INFO("[lsfg gpu] {} real frames: {:.3f} ms/frame (real copy {:.3f}, in {:.3f}, chain {:.3f}, out {:.3f}); "
                "present copies: gen {:.3f} ms, real {:.3f} ms ({} / {}); {} bad",
                p.frames, total / f, double(p.ns[kProfRealCopy]) / f, double(p.ns[kProfIn]) / f, chain / f,
                double(p.ns[kProfOut]) / f, gen_copy, real_copy, present_n[0], present_n[1], p.bad);
  }
  std::fill(std::begin(p.ns), std::end(p.ns), 0);
  std::fill(std::begin(p.calls), std::end(p.calls), 0);
  p.frames = p.bad = 0;
  p.report_ns = now;
}

void Blit(DkCmdBuf cmd, const DkImage &src, uint32_t sw, uint32_t sh, const DkImage &dst, uint32_t dw, uint32_t dh) {
  DkImageView sv, dv;
  dkImageViewDefaults(&sv, &src);
  dkImageViewDefaults(&dv, &dst);
  const DkImageRect sr{0, 0, 0, sw, sh, 1}, dr{0, 0, 0, dw, dh, 1};
  dkCmdBufBlitImage(cmd, &sv, &sr, &dv, &dr, (sw == dw && sh == dh) ? 0u : uint32_t(DkBlitFlag_FilterLinear), 0);
}

void Copy(DkCmdBuf cmd, const DkImage &src, const DkImage &dst, uint32_t w, uint32_t h) {
  DkImageView sv, dv;
  dkImageViewDefaults(&sv, &src);
  dkImageViewDefaults(&dv, &dst);
  const DkImageRect r{0, 0, 0, w, h, 1};
  dkCmdBufCopyImage(cmd, &sv, &r, &dv, &r, 0);
}

void Submit(DkQueue queue, DkCmdBuf cmd) {
  const DkCmdList list = dkCmdBufFinishList(cmd);
  dkQueueSubmitCommands(queue, list);
}

void PresentWorker() {
  // Keep LSFG's present thread on cores 0..2; never touch system Core 3.
  svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, 0x7);
  State &st = g_state;
  for (;;) {
    Job job;
    {
      std::unique_lock lock(st.mutex);
      st.cv.wait(lock, [&] { return !st.jobs.empty() || st.stop_worker; });
      if (st.jobs.empty() && st.stop_worker) {
        st.worker_done = true;
        st.cv.notify_all();
        return;
      }
      job = st.jobs.front();
    }
    plume::Deko3DSwapChain *swap = st.swap;
    const uint32_t k = job.k;
    const uint32_t w = swap->width, h = swap->height;
    dkCmdBufClear(st.present_cmd);
    dkCmdBufAddMemory(st.present_cmd, st.present_commands->block, k * 64 * 1024, 64 * 1024);
    static uint8_t prof_bin[2] = {0, 0};
    static bool prof_marked[2][2] = {{false, false}, {false, false}};
    const bool prof = st.prof.block != nullptr;
    if (prof) {
      uint64_t ns[2] = {0, 0};
      bool have[2] = {false, false};
      for (uint32_t j = 0; j < 2; ++j) {
        const uint32_t base = kSlices * kProfMarks + k * 4 + j * 2;
        const uint64_t a = ProfReport(st.prof, base)[1], b = ProfReport(st.prof, base + 1)[1];
        if (prof_marked[k][j] && a && b >= a) {
          ns[j] = dkTimestampToNs(b - a);
          have[j] = true;
        }
        ProfReport(st.prof, base)[1] = 0;
        ProfReport(st.prof, base + 1)[1] = 0;
        prof_marked[k][j] = false;
      }
      std::lock_guard lock(st.mutex);
      for (uint32_t j = 0; j < 2; ++j)
        if (have[j]) {
          st.prof.present_ns[j] += ns[j];
          ++st.prof.present_n[j];
        }
      if (have[1]) {
        st.prof.bin_present_ns[prof_bin[k]] += ns[0] + ns[1];
        ++st.prof.bin_present_jobs[prof_bin[k]];
      }
      prof_bin[k] = job.bin < kProfBins ? job.bin : 0;
    }
    dkQueueWaitFence(st.present_queue, &st.ready[k]);
    const auto show = [&](const DkImage &from, uint32_t fw, uint32_t fh, bool blit, int interval, bool generated) {
      const int target = dkQueueAcquireImage(st.present_queue, swap->swapchain);
      dkCmdBufBarrier(st.present_cmd, DkBarrier_Full, DkInvalidateFlags_Image);
      const uint32_t mark = kSlices * kProfMarks + k * 4 + (generated ? 0u : 2u);
      if (prof)
        dkCmdBufReportCounter(st.present_cmd, DkCounter_Timestamp, ProfAddr(st.prof, mark));
      if (blit || fw != w || fh != h)
        Blit(st.present_cmd, from, fw, fh, swap->textures[uint32_t(target)]->image, w, h);
      else
        Copy(st.present_cmd, from, swap->textures[uint32_t(target)]->image, w, h);
      dkCmdBufBarrier(st.present_cmd, DkBarrier_Full, DkInvalidateFlags_Image);
      if (prof) {
        dkCmdBufReportCounter(st.present_cmd, DkCounter_Timestamp, ProfAddr(st.prof, mark + 1));
        prof_marked[k][generated ? 0 : 1] = true;
      }
      Submit(st.present_queue, st.present_cmd);
      if (interval != st.interval_now) {
        dkSwapchainSetSwapInterval(swap->swapchain, uint32_t(interval));
        st.interval_now = interval;
      }
      dkQueuePresentImage(st.present_queue, swap->swapchain, target);
      static uint64_t hud_start = 0, pace_start = 0, last_t = 0;
      static uint32_t hud_gens = 0, hud_reals = 0, pace_gens = 0, pace_reals = 0, over25 = 0;
      static double sum_gen = 0, sum_real = 0, worst = 0;
      const uint64_t t = NowNs();
      if (last_t) {
        const double ms = double(t - last_t) / 1e6;
        (generated ? sum_gen : sum_real) += ms;
        worst = std::max(worst, ms);
        over25 += ms > 25.0;
      }
      (generated ? hud_gens : hud_reals) += 1;
      (generated ? pace_gens : pace_reals) += 1;
      last_t = t;
      if (!hud_start)
        hud_start = t;
      if (t - hud_start >= 500000000ull) {
        const double sec = double(t - hud_start) / 1e9;
        g_shown_fps.store(float(double(hud_gens + hud_reals) / sec), std::memory_order_relaxed);
        g_real_fps.store(float(double(hud_reals) / sec), std::memory_order_relaxed);
        hud_start = t;
        hud_gens = hud_reals = 0;
      }
      if (!pace_start)
        pace_start = t;
      if (t - pace_start >= 10000000000ull) {
        const double sec = double(t - pace_start) / 1e9;
        REXLOG_INFO("[lsfg pace] {:.0f} s: {:.1f} fps ({} gen, {} real); mean gen {:.1f} ms, real {:.1f} ms; "
                    "worst {:.1f} ms; {} >25 ms",
                    sec, double(pace_gens + pace_reals) / sec, pace_gens, pace_reals,
                    pace_gens ? sum_gen / pace_gens : 0.0, pace_reals ? sum_real / pace_reals : 0.0, worst, over25);
        pace_start = t;
        pace_gens = pace_reals = over25 = 0;
        sum_gen = sum_real = worst = 0;
      }
    };
    for (uint32_t g = 0; g < job.gens; ++g) {
      show(job.gen ? *job.gen : st.disp_gen[k][g]->image, job.gen ? job.gen_w : w, job.gen ? job.gen_h : h,
           job.gen_blit, job.interval_gen, true);
      const uint64_t until = NowNs() + uint64_t(std::max(0.0, job.step_ns - 2e6));
      while (NowNs() < until)
        svcSleepThread(int64_t(std::min<uint64_t>(until - NowNs(), 1000000)));
    }
    show(job.real ? *job.real : st.disp_real[k]->image, w, h, job.real_blit, job.interval_real, false);
    if (job.hold) {
      const uint64_t until = NowNs() + uint64_t(std::max(0.0, job.step_ns - 2e6));
      while (NowNs() < until)
        svcSleepThread(int64_t(std::min<uint64_t>(until - NowNs(), 1000000)));
    }
    dkQueueSignalFence(st.present_queue, &st.done[k], false);
    dkQueueFlush(st.present_queue);
    {
      std::lock_guard lock(st.mutex);
      st.jobs.pop_front();
      st.busy[k] = false;
      st.done_used[k] = true;
    }
    st.cv.notify_all();
  }
}

void EnsurePresentThread(DkDevice dev) {
  State &st = g_state;
  if (st.present_queue)
    return;
  DkQueueMaker qm;
  dkQueueMakerDefaults(&qm, dev);
  qm.flags = DkQueueFlags_Graphics;
  qm.commandMemorySize = DK_QUEUE_MIN_CMDMEM_SIZE;
  qm.flushThreshold = DK_QUEUE_MIN_CMDMEM_SIZE / 8;
  st.present_queue = dkQueueCreate(&qm);
  if (!st.present_queue)
    Fail("no present queue");
  DkCmdBufMaker m;
  dkCmdBufMakerDefaults(&m, dev);
  st.present_cmd = dkCmdBufCreate(&m);
  st.present_commands =
      std::make_unique<Block>(dev, 2 * 64 * 1024, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
  {
    std::lock_guard lock(st.mutex);
    st.stop_worker = false;
    st.worker_started = true;
    st.worker_done = false;
  }
  banjo::renut_gpu::StartLongLivedThread(&PresentWorker, 64 * 1024);
}

void WaitPresentIdle() {
  State &st = g_state;
  if (!st.present_queue)
    return;
  {
    std::unique_lock lock(st.mutex);
    st.cv.wait(lock, [&] { return st.jobs.empty() && !st.busy[0] && !st.busy[1]; });
  }
  dkQueueWaitIdle(st.present_queue);
}

struct CheckDiff {
  uint64_t colour = 0, alpha = 0;
};
CheckDiff CompareTexels(const uint8_t *a, const uint8_t *b, size_t count) {
  CheckDiff d;
  if (std::memcmp(a, b, count * 4) == 0)
    return d;
  for (size_t i = 0; i < count; ++i, a += 4, b += 4) {
    d.colour += a[0] != b[0] || a[1] != b[1] || a[2] != b[2];
    d.alpha += a[3] != b[3];
  }
  return d;
}

}  // namespace

void KickPrepareIfNeeded() {
  if (g_prep.shutting_down.load(std::memory_order_acquire))
    return;
  const bool perf = REXCVAR_GET(renut_lsfg_performance);
  const int mode = REXCVAR_GET(renut_lsfg_mode);

  if (g_prep.running.load(std::memory_order_acquire))
    return;

  std::string cache_dir;
  if (FindReadableCache(perf, cache_dir)) {
    std::lock_guard lock(g_prep.mutex);
    if (g_prep.checked_perf.load(std::memory_order_relaxed) != perf ||
        g_prep.state.load(std::memory_order_relaxed) != int(PrepState::kReady)) {
      g_prep.checked_perf.store(perf, std::memory_order_release);
      g_prep.cache_dirty.store(true, std::memory_order_release);
      g_prep.last_error.clear();
      g_prep.state.store(int(PrepState::kReady), std::memory_order_release);
      REXLOG_INFO("[lsfg] detected cache: {} ({})", cache_dir, perf ? "Performance" : "Quality");
    }
    return;
  }

  std::string dll_path, cache_root;
  if (!FindLosslessDll(dll_path, cache_root)) {
    std::lock_guard lock(g_prep.mutex);
    g_prep.checked_perf.store(perf, std::memory_order_release);
    g_prep.state.store(int(PrepState::kNotInstalled), std::memory_order_release);
    if (!g_prep.not_installed_logged) {
      g_prep.not_installed_logged = true;
      REXLOG_INFO("[lsfg] not installed: place Lossless.dll in {}/lsfg/ or {}/ (mode={}, off until installed)",
                  PortFolder(), SharedFolder(), mode);
    }
    return;
  }

  // Found Lossless.dll without a prepared cache for this mode.
  {
    std::lock_guard lock(g_prep.mutex);
    g_prep.dll_path = dll_path;
    g_prep.write_cache_dir = cache_root + (perf ? "/Performance" : "/Quality");
    g_prep.compile_perf = perf;
    g_prep.checked_perf.store(perf, std::memory_order_release);
    if (mode <= 0) {
      g_prep.state.store(int(PrepState::kReadyDll), std::memory_order_release);
      return;
    }
    if (g_prep.state.load(std::memory_order_relaxed) == int(PrepState::kError) &&
        g_prep.compile_perf == perf) {
      // Do not spin-retry an error automatically unless user switches mode/perf in menu.
      return;
    }
    if (g_prep.running.exchange(true, std::memory_order_acq_rel))
      return;
    g_prep.state.store(int(PrepState::kCompiling), std::memory_order_release);
  }
  banjo::renut_gpu::StartLongLivedThread(&PrepareWorker, 1024u << 10);
}

std::string StatusText() {
  const auto st = PrepState(g_prep.state.load(std::memory_order_acquire));
  switch (st) {
    case PrepState::kUnchecked:
      return "LSFG: Checking...";
    case PrepState::kNotInstalled:
      return "LSFG: Not installed (put Lossless.dll in lsfg/)";
    case PrepState::kReadyDll:
      return "LSFG: Lossless.dll found (enable mode to compile)";
    case PrepState::kCompiling:
      return fmt::format("LSFG: Compiling shaders... ({}/{})", g_prep.done.load(std::memory_order_relaxed),
                         g_prep.total.load(std::memory_order_relaxed));
    case PrepState::kReady:
      if (Active())
        return fmt::format("LSFG: Active ({:.0f} real -> {:.0f} shown)", RealFps(), ShownFps());
      return "LSFG: Ready";
    case PrepState::kError: {
      std::lock_guard lock(g_prep.mutex);
      return fmt::format("LSFG: Error ({})", g_prep.last_error);
    }
  }
  return "LSFG: Off";
}

float ShownFps() { return g_shown_fps.load(std::memory_order_relaxed); }
float RealFps() { return g_real_fps.load(std::memory_order_relaxed); }

uint32_t Planned(bool is_deko3d, uint32_t swap_images) {
  if (!is_deko3d || g_prep.shutting_down.load(std::memory_order_acquire)) {
    g_renut_lsfg_hold_fps.store(0, std::memory_order_relaxed);
    return 0;
  }
  const int mode = REXCVAR_GET(renut_lsfg_mode);
  static bool logged = false;
  if (!logged) {
    logged = true;
    REXLOG_INFO("[lsfg] mode {}, {} swap images", mode, swap_images);
    KickPrepareIfNeeded();
  }
  if (mode <= 0 || blur::g_renut_game_menu_open.load(std::memory_order_relaxed)) {
    g_renut_lsfg_hold_fps.store(0, std::memory_order_relaxed);
    return 0;
  }
  const bool perf = REXCVAR_GET(renut_lsfg_performance);
  if (g_prep.checked_perf.load(std::memory_order_acquire) != perf)
    KickPrepareIfNeeded();
  if (g_prep.state.load(std::memory_order_acquire) != int(PrepState::kReady)) {
    g_renut_lsfg_hold_fps.store(0, std::memory_order_relaxed);
    return 0;
  }
  const int cap = BlurFrameCapNow();
  if (cap > 0 && cap < 40) {
    g_renut_lsfg_hold_fps.store(0, std::memory_order_relaxed);
    return 0;
  }
  if (plume::Deko3DGetOptions().swapchainCompression) {
    static bool said = false;
    if (!said)
      REXLOG_WARN("[lsfg] off: needs ssasr_present_uncompressed = true");
    said = true;
    g_renut_lsfg_hold_fps.store(0, std::memory_order_relaxed);
    return 0;
  }
  return 1u;
}

bool Active() {
  std::lock_guard lock(g_state.mutex);
  return g_state.active;
}

void Drain() {
  State &st = g_state;
  {
    std::unique_lock lock(st.mutex);
    if (!st.active)
      return;
    st.cv.wait(lock, [&] { return st.jobs.empty() && !st.busy[0] && !st.busy[1]; });
    st.active = false;
  }
  g_renut_lsfg_hold_fps.store(0, std::memory_order_relaxed);
  g_shown_fps.store(0.0f, std::memory_order_relaxed);
  g_real_fps.store(0.0f, std::memory_order_relaxed);
  if (st.present_queue)
    dkQueueWaitIdle(st.present_queue);
  if (st.interval_now != 1 && st.swap && st.swap->swapchain) {
    dkSwapchainSetSwapInterval(st.swap->swapchain, 1);
    st.interval_now = 1;
  }
  if (st.gen)
    st.gen->Reset();
  st.last_ns = 0;
}

void Shutdown() {
  g_prep.shutting_down.store(true, std::memory_order_release);
  g_renut_lsfg_hold_fps.store(0, std::memory_order_relaxed);
  // Wait briefly if the shader compile coordinator is running (plume's uam thread is still alive here).
  while (g_prep.running.load(std::memory_order_acquire))
    svcSleepThread(10'000'000);
  Drain();
  State &st = g_state;
  if (st.present_queue) {
    {
      std::unique_lock lock(st.mutex);
      st.stop_worker = true;
      st.cv.notify_all();
      if (st.worker_started)
        st.cv.wait(lock, [&] { return st.worker_done; });
    }
    dkQueueWaitIdle(st.present_queue);
  }
  if (st.queue)
    dkQueueWaitIdle(st.queue);
  st.gen.reset();
  for (int j = 0; j < 2; ++j) {
    st.disp_real[j].reset();
    st.disp_full[j].reset();
    for (uint32_t g = 0; g < kMaxGens; ++g)
      st.disp_gen[j][g].reset();
  }
  st.dump.reset();
  st.check.reset();
  st.prof.block.reset();
  st.present_commands.reset();
  st.commands.reset();
  if (st.present_cmd) {
    dkCmdBufDestroy(st.present_cmd);
    st.present_cmd = nullptr;
  }
  if (st.present_queue) {
    dkQueueDestroy(st.present_queue);
    st.present_queue = nullptr;
  }
  if (st.cmd) {
    dkCmdBufDestroy(st.cmd);
    st.cmd = nullptr;
  }
  st.swap = nullptr;
  st.queue = nullptr;
  st.device = nullptr;
}

bool HistoryTargets(uint32_t width, uint32_t height, DkImageFormat swap_format) {
  static const bool on = REXCVAR_GET(renut_lsfg_draw_into_history) && REXCVAR_GET(renut_lsfg_real_from_history);
  (void)width;
  if (!on || (swap_format != DkImageFormat_RGBA8_Unorm && swap_format != DkImageFormat_BGRA8_Unorm))
    return false;
  return height <= GeneratorMaxHeight();
}
bool DrawIntoHistoryNow() {
  const int ab = banjo::renut_gpu::g_ab_off.load(std::memory_order_relaxed);
  return ab != kAbDrawIntoHistory && ab != kAbRealFromHistory;
}
bool DrawIntoSlotNow() {
  static const bool on = REXCVAR_GET(renut_lsfg_draw_into_slot);
  return on && banjo::renut_gpu::g_ab_off.load(std::memory_order_relaxed) != kAbDrawIntoSlot;
}
void BeforeDraw(uint32_t index) {
  State &st = g_state;
  for (uint32_t j = 0; j < 2; ++j) {
    if (st.real_from[j] != int(index))
      continue;
    {
      std::unique_lock lock(st.mutex);
      st.cv.wait(lock, [&] { return !st.busy[j]; });
    }
    if (st.queue && st.done_used[j])
      dkQueueWaitFence(st.queue, &st.done[j]);
    st.real_from[j] = -1;
  }
}

void SubmitFrame(plume::Deko3DSwapChain *swap, const DkImage &real, const FrameImages &images) {
  if (g_prep.shutting_down.load(std::memory_order_acquire))
    return;
  State &st = g_state;
  if (g_prep.cache_dirty.exchange(false, std::memory_order_acq_rel))
    st.failed_key = 0;
  DkDevice dev = swap->device->dk;
  DkQueue queue = swap->device->queue;
  const uint32_t ow = swap->width, oh = swap->height;
  static const bool waves_key = REXCVAR_GET(renut_lsfg_waves), direct_key = REXCVAR_GET(renut_lsfg_direct_out),
                    history_key = REXCVAR_GET(renut_lsfg_real_from_history);
  static const bool blit_key = REXCVAR_GET(renut_lsfg_blit_copies);
  static const bool scale_key = REXCVAR_GET(renut_lsfg_scale_at_present);
  static const double profile_s = REXCVAR_GET(renut_lsfg_profile), check_s = REXCVAR_GET(renut_lsfg_check);
  static const bool profile_passes = profile_s > 0.0 && REXCVAR_GET(renut_lsfg_profile_passes);
  const int ab = banjo::renut_gpu::g_ab_off.load(std::memory_order_relaxed);
  if (!st.cmd) {
    st.device = dev;
    st.queue = queue;
    DkCmdBufMaker m;
    dkCmdBufMakerDefaults(&m, dev);
    st.cmd = dkCmdBufCreate(&m);
    st.commands = std::make_unique<Block>(dev, kSlices * kSliceSize,
                                          DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    if (profile_s > 0.0) {
      std::lock_guard lock(st.mutex);
      st.prof.block = std::make_unique<Block>(dev, (kSlices * kProfMarks + 2 * 4) * 16,
                                              DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
      std::memset(st.prof.block->cpu(), 0, (kSlices * kProfMarks + 2 * 4) * 16);
    }
  }
  EnsurePresentThread(dev);

  const uint32_t k = st.next_k++ % 2;
  {
    std::unique_lock lock(st.mutex);
    st.cv.wait(lock, [&] { return !st.busy[k]; });
    st.swap = swap;
    st.active = true;
  }
  st.real_from[k] = -1;
  const DkImageFormat format = swap->textures[0]->format;
  const bool plain_swap = format == DkImageFormat_RGBA8_Unorm || format == DkImageFormat_BGRA8_Unorm;
  const DkImageFormat gen_format = direct_key && plain_swap ? DkImageFormat_RGBA8_Unorm : format;
  const uint32_t max_h = GeneratorMaxHeight();
  uint32_t gw = ow, gh = oh;
  if (gh > max_h) {
    gw = (ow * max_h / oh) & ~1u;
    gh = max_h;
  }
  const bool at_present = scale_key && gen_format == DkImageFormat_RGBA8_Unorm;
  const uint32_t dgw = at_present ? gw : ow, dgh = at_present ? gh : oh;
  if (!st.disp_gen[k][0] || st.disp_w != ow || st.disp_h != oh || st.disp_format != format ||
      st.disp_gen_format != gen_format || st.disp_gen_w != dgw || st.disp_gen_h != dgh) {
    if (st.disp_gen[k][0]) {
      WaitPresentIdle();
      dkQueueWaitIdle(queue);
    }
    for (uint32_t j = 0; j < 2; ++j) {
      st.disp_real[j].reset();
      st.disp_full[j].reset();
      for (uint32_t g = 0; g < kMaxGens; ++g)
        st.disp_gen[j][g] = std::make_unique<OwnImage>(dev, dgw, dgh, gen_format);
    }
    st.disp_format = format;
    st.disp_gen_format = gen_format;
    st.disp_w = ow;
    st.disp_h = oh;
    st.disp_gen_w = dgw;
    st.disp_gen_h = dgh;
    if (st.gen)
      st.gen->SetOutputs(&st.disp_gen[0][0]->image, &st.disp_gen[1][0]->image, dgw, dgh, gen_format);
  }

  const bool perf = REXCVAR_GET(renut_lsfg_performance);
  const uint32_t flow = uint32_t(REXCVAR_GET(renut_lsfg_flow));
  const uint32_t gens_wanted = 1u;
  const uint32_t key = (gw << 18) ^ (gh << 4) ^ (perf ? 2u : 0u) ^ (flow << 24) ^ gens_wanted;
  const bool external = images.history[0] && images.history[1];
  const bool history_gone = st.gen && st.gen->ExternalHistory() &&
                            !(external && st.gen->HasHistory(images.history[0], images.history[1]));
  if (st.gen && (history_gone || st.gen->width() != gw || st.gen->height() != gh || st.gen->performance() != perf ||
                 st.gen->flow() != (flow >= 3 ? 4u : flow >= 2 ? 2u : 1u) || st.gen->GeneratedCount() != gens_wanted)) {
    WaitPresentIdle();
    dkQueueWaitIdle(queue);
    st.gen.reset();
    st.real_from[0] = st.real_from[1] = -1;
  }
  if (!st.gen && st.failed_key != key) {
    try {
      st.gen = std::make_unique<FrameGen>(dev, gw, gh, flow, perf, gens_wanted);
      st.gen->SetOutputs(&st.disp_gen[0][0]->image, &st.disp_gen[1][0]->image, dgw, dgh, gen_format);
    } catch (const std::exception &e) {
      st.failed_key = key;
      {
        std::lock_guard lock(g_prep.mutex);
        g_prep.last_error = e.what();
        g_prep.state.store(int(PrepState::kError), std::memory_order_release);
      }
      REXLOG_WARN("[lsfg] unavailable: {} (real frames only)", e.what());
    }
    st.history_refused = false;
  }
  if (st.gen && external && !st.gen->ExternalHistory() && !st.history_refused && gw == ow && gh == oh) {
    WaitPresentIdle();
    dkQueueWaitIdle(queue);
    st.real_from[0] = st.real_from[1] = -1;
    st.history_refused = !st.gen->SetHistory(images.history[0], images.history[1], ow, oh);
    REXLOG_INFO("[lsfg] history images: {}", st.history_refused ? "generator's own" : "zero-copy render targets");
  }
  const bool drawn = images.drawn >= 0;
  const bool in_place = drawn && st.gen && st.gen->ExternalHistory() && &st.gen->History(uint32_t(images.drawn)) == &real;
  if (in_place)
    st.gen->AlignInput(uint32_t(images.drawn));
  const bool no_blit_in = in_place && st.gen->InputIndex() == uint32_t(images.drawn) % 2u;

  const uint64_t now = NowNs();
  if (st.last_ns) {
    const double d = std::min(100e6, double(now - st.last_ns));
    if (d >= 250e6 && st.gen)
      st.gen->Reset();
    st.real_ema_ns = st.real_ema_ns > 0 ? st.real_ema_ns * 0.85 + d * 0.15 : d;
  }
  st.last_ns = now;

  const uint32_t i = st.slice++ % kSlices;
  if (st.fence_used[i])
    dkFenceWait(&st.fences[i], -1);
  ProfCollect(i);
  dkCmdBufClear(st.cmd);
  dkCmdBufAddMemory(st.cmd, st.commands->block, i * kSliceSize, kSliceSize);

  const bool same_size = st.gen && gw == ow && gh == oh;
  const bool full_size = st.gen && (dgw != ow || dgh != oh) && ab == kAbScaleAtPresent;
  const uint32_t input = st.gen ? st.gen->InputIndex() : 0u;
  const bool from_history = drawn || (history_key && ab != kAbRealFromHistory && same_size && plain_swap);
  const bool kept = !from_history && images.kept >= int(kKeptFirst) && images.kept < int(kKeptFirst + 2);
  const bool blit_copies = blit_key && ab != kAbBlitCopies;
  const bool real_blit = blit_copies || (from_history && format != DkImageFormat_RGBA8_Unorm);

  static int dumps_left = -1;
  static uint64_t next_dump_ns = 0;
  if (dumps_left < 0) {
    dumps_left = REXCVAR_GET(renut_lsfg_dump);
    next_dump_ns = now + 120000000000ull;
  }
  const bool want_dump = st.gen && dumps_left > 0 && now >= next_dump_ns;
  const bool direct = direct_key && ab != kAbDirectOut && st.gen && st.gen->DirectOutputs() && !want_dump && !full_size;
  const bool want_check = check_s > 0.0 && st.gen && !want_dump && (st.next_check_ns == 0 || now >= st.next_check_ns);
  const bool check_real = (from_history && !drawn) || kept;

  uint32_t wait_done = 1u << k;
  if (st.gen && !no_blit_in)
    for (uint32_t j = 0; j < 2; ++j)
      if (st.real_from[j] == int(input)) {
        std::unique_lock lock(st.mutex);
        st.cv.wait(lock, [&] { return !st.busy[j]; });
        st.real_from[j] = -1;
        wait_done |= 1u << j;
      }
  for (uint32_t j = 0; j < 2; ++j)
    if ((wait_done >> j & 1u) && st.done_used[j])
      dkQueueWaitFence(queue, &st.done[j]);
  dkCmdBufBarrier(st.cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
  ProfBegin(i, ProfBin(ab));
  ProfMark(st.cmd, kProfStart);
  if (!from_history && !kept) {
    if (!st.disp_real[k])
      st.disp_real[k] = std::make_unique<OwnImage>(dev, ow, oh, format);
    if (blit_copies)
      Blit(st.cmd, real, ow, oh, st.disp_real[k]->image, ow, oh);
    else
      Copy(st.cmd, real, st.disp_real[k]->image, ow, oh);
    if (st.prof.block) {
      dkCmdBufBarrier(st.cmd, DkBarrier_Primitives, 0);
      ProfMark(st.cmd, kProfRealCopy);
    }
  }
  bool ready = false;
  bool dumping = false, checking = false;
  FrameGen::Options options;
  if (st.gen) {
    if (!no_blit_in)
      Blit(st.cmd, real, ow, oh, st.gen->Input(), gw, gh);
    const uint32_t phase_now = st.gen->Phase();
    options.waves = waves_key && ab != kAbWaves;
    options.direct_slot = direct ? int(k) : -1;
    options.pass_marks = profile_passes;
    st.gen->Begin(st.cmd);
    ProfMark(st.cmd, kProfIn);
    st.gen->Dispatches(st.cmd, phase_now, options);
    st.gen->End(st.cmd);
    ProfMark(st.cmd, kProfChain);
    ready = st.gen->Advance();
    if (ready && want_dump) {
      dumping = true;
      next_dump_ns = now + 10000000000ull;
      if (!st.dump || st.dump_w != gw || st.dump_h != gh) {
        st.dump = std::make_unique<Block>(dev, gw * gh * 12u, DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached);
        st.dump_w = gw;
        st.dump_h = gh;
      }
      const DkImage *dump_imgs[3] = {&st.gen->History(phase_now + 1), &st.gen->Generated(0), &st.gen->History(phase_now)};
      for (int j = 0; j < 3; ++j) {
        DkImageView v;
        dkImageViewDefaults(&v, dump_imgs[j]);
        const DkImageRect r{0, 0, 0, gw, gh, 1};
        const DkCopyBuf d{st.dump->gpu() + uint64_t(j) * gw * gh * 4u, gw * 4u, gw * gh * 4u};
        dkCmdBufCopyImageToBuffer(st.cmd, &v, &r, &d, 0);
      }
      dkCmdBufBarrier(st.cmd, DkBarrier_Full, DkInvalidateFlags_L2Cache);
      if (dumps_left > 0)
        --dumps_left;
      static int dump_index = 0;
      st.dump_w = gw | (uint32_t(dump_index++) << 24);
    }
    if (ready && want_check) {
      checking = true;
      st.next_check_ns = now + uint64_t(check_s * 1e9);
      const uint64_t gen_bytes = uint64_t(gw) * gh * 4u, out_bytes = uint64_t(ow) * oh * 4u;
      const uint64_t bytes = 2 * gen_bytes + 2 * out_bytes;
      if (!st.check || st.check_bytes != bytes) {
        st.check = std::make_unique<Block>(dev, uint32_t(bytes), DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached);
        st.check_bytes = bytes;
      }
      const auto read_back = [&](const DkImage &image, uint32_t w, uint32_t h, uint64_t offset) {
        DkImageView v;
        dkImageViewDefaults(&v, &image);
        const DkImageRect r{0, 0, 0, w, h, 1};
        const DkCopyBuf d{st.check->gpu() + offset, w * 4u, w * h * 4u};
        dkCmdBufCopyImageToBuffer(st.cmd, &v, &r, &d, 0);
      };
      read_back(direct ? st.disp_gen[k][0]->image : st.gen->Generated(0), gw, gh, 0);
      dkCmdBufBarrier(st.cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
      st.gen->Begin(st.cmd);
      st.gen->Dispatches(st.cmd, phase_now, FrameGen::Options{});
      st.gen->End(st.cmd);
      read_back(st.gen->Generated(0), gw, gh, gen_bytes);
      if (check_real) {
        if (!st.disp_real[k])
          st.disp_real[k] = std::make_unique<OwnImage>(dev, ow, oh, format);
        const DkImage &shown = kept ? real : st.gen->History(phase_now);
        if (real_blit)
          Blit(st.cmd, shown, ow, oh, st.disp_real[k]->image, ow, oh);
        else
          Copy(st.cmd, shown, st.disp_real[k]->image, ow, oh);
        dkCmdBufBarrier(st.cmd, DkBarrier_Full, DkInvalidateFlags_Image);
        read_back(real, ow, oh, 2 * gen_bytes);
        read_back(st.disp_real[k]->image, ow, oh, 2 * gen_bytes + out_bytes);
      }
      dkCmdBufBarrier(st.cmd, DkBarrier_Full, DkInvalidateFlags_L2Cache);
    }
    if (ready && !direct) {
      if (full_size && !st.disp_full[k])
        st.disp_full[k] = std::make_unique<OwnImage>(dev, ow, oh, gen_format);
      if (full_size)
        Blit(st.cmd, st.gen->Generated(0), gw, gh, st.disp_full[k]->image, ow, oh);
      else
        for (uint32_t g = 0; g < st.gen->GeneratedCount() && g < kMaxGens; ++g)
          Blit(st.cmd, st.gen->Generated(g), gw, gh, st.disp_gen[k][g]->image, dgw, dgh);
    }
  }
  dkCmdBufBarrier(st.cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
  ProfMark(st.cmd, kProfOut);
  if (st.prof.block && (dumping || checking))
    st.prof.skip[i] = true;
  Submit(queue, st.cmd);
  dkQueueSignalFence(queue, &st.ready[k], true);
  dkQueueSignalFence(queue, &st.fences[i], false);
  st.fence_used[i] = true;
  dkQueueFlush(queue);
  if (dumping) {
    dkQueueWaitIdle(queue);
    const uint32_t index = st.dump_w >> 24;
    st.dump_w &= 0xFFFFFFu;
    armDCacheFlush(st.dump->cpu(), size_t(gw) * gh * 12u);
    const std::string dump_folder = PortFolder() + "/lsfgdump";
    mkdir(dump_folder.c_str(), 0777);
    const std::string path = dump_folder + "/d" + std::to_string(index) + ".rgba";
    if (FILE *f = std::fopen(path.c_str(), "wb")) {
      const uint32_t wh[2] = {gw, gh};
      std::fwrite(wh, sizeof(wh), 1, f);
      std::fwrite(st.dump->cpu(), 1, size_t(gw) * gh * 12u, f);
      std::fclose(f);
    }
    REXLOG_INFO("[lsfg] dump {} written ({}x{})", path, gw, gh);
  }
  if (checking) {
    dkQueueWaitIdle(queue);
    armDCacheFlush(st.check->cpu(), size_t(st.check_bytes));
    const auto *bytes = static_cast<const uint8_t *>(st.check->cpu());
    const size_t gen_texels = size_t(gw) * gh, out_texels = size_t(ow) * oh;
    const CheckDiff gen_diff = CompareTexels(bytes, bytes + gen_texels * 4, gen_texels);
    CheckDiff real_diff;
    if (check_real)
      real_diff = CompareTexels(bytes + gen_texels * 8, bytes + gen_texels * 8 + out_texels * 4, out_texels);
    const bool same = !gen_diff.colour && !gen_diff.alpha && !real_diff.colour && !real_diff.alpha;
    ++st.checks;
    st.check_failures += !same;
    REXLOG_INFO("[lsfg check] {}: gen diff ({}/{}) real diff ({}/{}) checks={} fail={}",
                same ? "OK" : "DIFF", gen_diff.colour, gen_diff.alpha, real_diff.colour, real_diff.alpha, st.checks,
                st.check_failures);
  }

  constexpr double kRefreshNs = 1e9 / 60.0;
  Job job;
  job.k = k;
  job.gens = ready ? std::min(st.gen->GeneratedCount(), kMaxGens) : 0u;
  job.interval_real = 1;
  const int mode_now = REXCVAR_GET(renut_lsfg_mode);
  const double hold_ns = mode_now == 2 ? 1e9 / 25.0 : mode_now == 3 ? 1e9 / 20.0 : 0.0;
  static const bool low_latency = REXCVAR_GET(renut_lsfg_low_latency);
  const bool held = hold_ns > 0 && st.gen != nullptr;
  const int hold_fps = mode_now == 1 ? 30 : mode_now == 2 ? 25 : mode_now == 3 ? 20 : 0;
  g_renut_lsfg_hold_fps.store(low_latency && st.gen ? hold_fps : 0, std::memory_order_relaxed);
  job.hold = held && !low_latency;
  job.step_ns = std::max(st.real_ema_ns, hold_ns) / double(job.gens + 1);
  job.real = drawn || kept ? &real : from_history ? &st.gen->History(input) : &st.disp_real[k]->image;
  job.real_blit = real_blit;
  job.gen_blit = gen_format != format || blit_copies;
  job.gen = full_size ? &st.disp_full[k]->image : &st.disp_gen[k][0]->image;
  job.gen_w = full_size ? ow : dgw;
  job.gen_h = full_size ? oh : dgh;
  job.bin = ProfBin(ab);
  if (from_history)
    st.real_from[k] = drawn ? images.drawn : int(input);
  else if (kept)
    st.real_from[k] = images.kept;
  job.interval_gen = std::clamp(int(job.step_ns / kRefreshNs), 1, 4);
  {
    std::lock_guard lock(st.mutex);
    st.busy[k] = true;
    st.jobs.push_back(job);
  }
  st.cv.notify_all();
  ++st.real;
  st.shown += job.gens + 1;
  if (!st.report_ns)
    st.report_ns = now;
  if (now - st.report_ns >= 10000000000ull) {
    const double sec = double(now - st.report_ns) / 1e9;
    REXLOG_INFO("[lsfg] last {:.0f} s: {:.1f} real fps, {:.1f} shown (interval {})", sec, double(st.real) / sec,
                double(st.shown) / sec, job.interval_gen);
    st.real = st.shown = 0;
    st.report_ns = now;
  }
  if (st.prof.block) {
    if (!st.prof.report_ns)
      st.prof.report_ns = now;
    if (double(now - st.prof.report_ns) >= profile_s * 1e9)
      ProfReportLines(now);
  }
}

}  // namespace renut::gpu::lsfg_present

#endif  // RENUT_LSFG && PLUME_DEKO3D

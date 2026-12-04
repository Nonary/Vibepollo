/**
 * @file src/platform/windows/pyrowave_encode.cpp
 * @brief Windows PyroWave host encoder: Sunshine adapter around pyrowave_d3d11_core.
 */
// standard includes
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>

// platform includes
#include <winsock2.h>  // Must precede Windows SDK headers that include windows.h.
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

// local includes
#include "display.h"
#include "display_vram.h"
#include "pyrowave_d3d11_core.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/pyrowave_host.h"
#include "src/pyrowave_policy.h"
#include "src/utility.h"
#include "src/video_colorspace.h"
#include "utf_utils.h"
#ifdef SUNSHINE_ENABLE_NV_TRUEHDR
  #include "game_activity.h"
  #include "nv_truehdr.h"
  #include "rtx_hdr_runtime.h"
#endif

#if !defined(SUNSHINE_SHADERS_DIR)  // for testing this needs to be defined in cmake as we don't do an install
  #define SUNSHINE_SHADERS_DIR SUNSHINE_ASSETS_DIR "/shaders/directx"
#endif

using Microsoft::WRL::ComPtr;
using namespace std::literals;

namespace pyrowave::host {
  namespace {
    void log_core_message(int level, const std::string &message) {
      switch (level) {
        case 0:
          BOOST_LOG(debug) << message;
          break;
        case 1:
          BOOST_LOG(info) << message;
          break;
        case 2:
          BOOST_LOG(warning) << message;
          break;
        default:
          BOOST_LOG(error) << message;
          break;
      }
    }

    ComPtr<IDXGIAdapter> adapter_of(ID3D11Texture2D *texture) {
      ComPtr<ID3D11Device> device;
      texture->GetDevice(&device);
      ComPtr<IDXGIDevice> dxgi_device;
      ComPtr<IDXGIAdapter> adapter;
      if (device && SUCCEEDED(device.As(&dxgi_device))) {
        dxgi_device->GetAdapter(&adapter);
      }
      return adapter;
    }

    d3d11::color_matrix_t color_matrix_for(const video::sunshine_colorspace_t &colorspace) {
      d3d11::color_matrix_t matrix {};
      // UNORM plane outputs: normalized code values, like the NV12/P010 converters.
      if (const auto *vectors = video::color_vectors_from_colorspace(colorspace, true)) {
        static_assert(sizeof(*vectors) == sizeof(matrix), "video::color_t layout changed");
        std::memcpy(&matrix, vectors, sizeof(matrix));
      }
      return matrix;
    }

    class encoder_impl_t final: public encoder_t {
    public:
      encoder_impl_t(const session_params_t &params, std::shared_ptr<platf::display_t> display):
          params {params},
          display {std::move(display)},
          budget {params.framerate, params.bitrate_kbps, bitstream_capacity(params), params.critical_fec && params.framing == policy::framing_e::records, wire_budget(params)},
          encode_logger {debug, "PyroWave: encode (GPU wait)", "ms"},
          frame_size_logger {debug, "PyroWave: frame size", "KiB"},
          padding_logger {debug, "PyroWave: record padding", "%"},
          critical_logger {debug, "PyroWave: critical (coarsest level) share", "%"},
          encode_rate_logger {debug, "PyroWave: encode rate", "fps"},
          budget_logger {debug, "PyroWave: frame budget", "bytes"} {
        framing.framing = params.framing;
        framing.frame_header_bytes = params.frame_header_bytes;
        framing.shard_payload = policy::shard_payload_bytes(params.packetsize, params.frame_header_bytes);
        framing.max_frame_bytes = policy::max_frame_bytes(params.packetsize, params.critical_fec, params.frame_header_bytes);

        BOOST_LOG(info) << "PyroWave encoder session: "sv << params.width << 'x' << params.height
                        << (params.yuv444 ? " 4:4:4"sv : " 4:2:0"sv) << ", "sv << params.colorspace.bit_depth << "-bit "sv
                        << (video::colorspace_is_hdr(params.colorspace) ? "HDR"sv : "SDR"sv)
                        << ", framing "sv << (params.framing == policy::framing_e::records ? "records"sv : "length-prefixed"sv)
                        << " (shard payload "sv << framing.shard_payload << "), budget "sv << budget.bytes_per_frame() << " bytes/frame"sv;
      }

      int encode(platf::img_t &img_base, std::vector<std::uint8_t> &out, std::size_t &critical_bytes) override {
        critical_bytes = 0;
        if (failed) {
          return -1;
        }
        if (budget.bytes_per_frame() == 0) {
          return 1;
        }

        auto *img = dynamic_cast<platf::dxgi::img_d3d_t *>(&img_base);
        if (!img) {
          BOOST_LOG(error) << "PyroWave requires GPU (VRAM) capture; the selected capture method delivers system-memory frames"sv;
          failed = true;
          return -1;
        }
        if (!img->capture_texture) {
          // Nothing to encode yet and nothing that tells us the adapter.
          return 1;
        }

        if (!core && !create_core(*img)) {
          failed = true;
          return -1;
        }

        d3d11::source_t source;
        if (!img->blank) {
          auto *ctx = open_image(*img);
          if (!ctx) {
            failed = true;
            return -1;
          }
          // video.cpp routes PyroWave exclusively through the async pool. A
          // retained existing control block excludes pool reuse; all actual DDA/
          // WGC pixel writers acquire the capture resource's keyed mutex. Metadata
          // replacement is not pixel mutation of the independently pinned resource.
          source.capture_owner = img->weak_from_this().lock();
          source.capture_texture = img->capture_texture.get();
          source.capture_mutex = img->capture_mutex.get();
          source.lease = d3d11::source_lease_e::async_capture_pool;
          source.srv = ctx->srv.Get();
          source.mutex = ctx->mutex.Get();
          source.width = unsigned(img->width);
          source.height = unsigned(img->height);
          source.transfer = transfer_for(img->format);
          source.rotate_texture_steps = rotate_texture_steps();
        }

        out.clear();
        d3d11::frame_stats_t stats;
        auto frame_framing = framing;
        if (params.framing == policy::framing_e::records) {
          frame_framing.max_frame_bytes = budget.bytes_per_frame();
        }
        const auto result = core->encode(source, budget.bytes_per_frame(), frame_framing, out, &stats);
        if (result == d3d11::result_e::failed) {
          failed = true;
          return -1;
        }
        if (result == d3d11::result_e::skipped) {
          return 1;
        }

        encode_logger.collect_and_log(stats.encode_ms);
        frame_size_logger.collect_and_log(double(stats.frame_bytes) / 1024.0);
        if (stats.frame_bytes) {
          padding_logger.collect_and_log(100.0 * double(stats.records.padding_bytes) / double(stats.frame_bytes));
        }
        if (params.framing == policy::framing_e::records && framing.shard_payload) {
          critical_bytes = stats.records.critical_bytes;
          if (stats.frame_bytes) {
            critical_logger.collect_and_log(100.0 * double(critical_bytes) / double(stats.frame_bytes));
          }
        }
        return 0;
      }

      void set_bitrate(int bitrate_kbps) override {
        budget.set_bitrate(bitrate_kbps);
        BOOST_LOG(info) << "PyroWave: bitrate "sv << bitrate_kbps << " kbps, budget "sv << budget.bytes_per_frame() << " bytes/frame"sv;
      }

      void on_frame(std::chrono::steady_clock::time_point when) override {
        budget.on_frame(when);
        encode_rate_logger.collect_and_log(budget.frame_fps());
        budget_logger.collect_and_log(budget.bytes_per_frame());
      }

    private:
      struct img_ctx_t {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11Texture2D> capture_texture_identity;
        ComPtr<IDXGIKeyedMutex> mutex;
        ComPtr<ID3D11ShaderResourceView> srv;
        std::weak_ptr<const platf::img_t> img_weak;
      };

#ifdef SUNSHINE_ENABLE_NV_TRUEHDR
      bool convert_rtx_hdr(ID3D11Texture2D *input, d3d11::source_t &frame) {
        const RECT capture_rect {display->offset_x, display->offset_y, display->offset_x + display->width, display->offset_y + display->height};
        const auto state = rtx_hdr_runtime.update_for_frame(capture_rect);
        frame.sdr_white_nits = platf::rtx_hdr::sdr_brightness_to_white_nits(state.sdr_brightness);
        D3D11_TEXTURE2D_DESC desc {};
        input->GetDesc(&desc);
        const bool sdr = desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                         desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                         desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
        const char *mode = sdr ? "neutral SDR-to-PQ" : "native HDR";
        if (sdr && state.enabled) {
          if (!platf::game_activity::display_mode_change_in_flight()) {
            if (!truehdr) {
              truehdr = std::make_unique<platf::dxgi::nv_truehdr_t>();
            }
            if (!truehdr->available()) {
              (void) truehdr->init(core->device());
            }
          }
          mode = "waiting for NGX TrueHDR; neutral SDR-to-PQ";
          if (truehdr && truehdr->available()) {
            platf::dxgi::truehdr_params_t values;
            values.enabled = true;
            values.contrast = state.contrast;
            values.saturation = state.saturation;
            values.middle_gray = state.middle_gray;
            values.peak_brightness = std::clamp(state.peak_brightness, 400, 2000);
            const float scale = values.peak_brightness > 1000 ? values.peak_brightness / 1000.0f : 1.0f;
            // Match the codec converters' compensation for NGX's output ceiling.
            if (scale > 1.0f) {
              values.middle_gray = std::clamp(int(std::lround(values.middle_gray / scale)), 10, 100);
              values.peak_brightness = 1000;
            }
            if (auto *converted = truehdr->convert(input, values)) {
              if (converted != truehdr_texture.Get()) {
                truehdr_srv.Reset();
                truehdr_texture.Reset();
                if (FAILED(core->device()->CreateShaderResourceView(converted, nullptr, &truehdr_srv))) {
                  return false;
                }
                truehdr_texture = converted;
              }
              frame.srv = truehdr_srv.Get();
              frame.transfer = d3d11::transfer_e::truehdr_pq;
              frame.luminance_scale = scale;
              mode = "NGX TrueHDR active";
            } else {
              mode = "NGX unavailable for frame; neutral SDR-to-PQ";
            }
          }
        }
        if (last_truehdr_mode != mode) {
          BOOST_LOG(info) << "PyroWave RTX HDR: " << mode;
          last_truehdr_mode = mode;
        }
        return true;
      }
#endif

      bool create_core(platf::dxgi::img_d3d_t &img) {
        auto adapter = adapter_of(img.capture_texture.get());
        if (!adapter) {
          BOOST_LOG(error) << "PyroWave: could not determine the capture adapter"sv;
          return false;
        }

        if (params.rtx_hdr) {
          DXGI_ADAPTER_DESC desc {};
          if (FAILED(adapter->GetDesc(&desc)) || desc.VendorId != 0x10de || !video::colorspace_is_hdr(params.colorspace) || params.colorspace.bit_depth < 10) {
            BOOST_LOG(error) << "PyroWave RTX HDR requires an NVIDIA adapter and a 10-bit HDR stream";
            return false;
          }
        }
        d3d11::core_config_t config;
        config.width = params.width;
        config.height = params.height;
        config.capture_wait = std::chrono::ceil<std::chrono::milliseconds>(std::chrono::duration<double>(1.0 / params.framerate));
        config.yuv444 = params.yuv444;
        config.ten_bit = params.colorspace.bit_depth > 8;
        config.high_queue_priority = params.high_queue_priority;
        config.color_matrix = color_matrix_for(params.colorspace);
        if (params.rtx_hdr) {
#ifdef SUNSHINE_ENABLE_NV_TRUEHDR
          config.transform_rgb = [this](ID3D11Texture2D *input, d3d11::source_t &source) {
            return convert_rtx_hdr(input, source);
          };
#else
          BOOST_LOG(error) << "PyroWave RTX HDR is unavailable in this build";
          return false;
#endif
        }
        config.shader_path = utf_utils::from_utf8(SUNSHINE_SHADERS_DIR "/convert_pyrowave_cs.hlsl");
#ifdef SUNSHINE_PYROWAVE_D3D12_CONVERSION
        // The D3D12 compute queue is the default conversion path. The RTX HDR
        // transform produces its own RGB texture and stays on D3D11. Setting
        // VIBEPOLLO_PYROWAVE_CONVERSION=d3d11 forces D3D11 for a session.
        const char *conversion_override = std::getenv("VIBEPOLLO_PYROWAVE_CONVERSION");
        const bool force_d3d11 = conversion_override && std::string_view(conversion_override) == "d3d11"sv;
        if (force_d3d11) {
          BOOST_LOG(warning) << "PyroWave: VIBEPOLLO_PYROWAVE_CONVERSION=d3d11 is set; the D3D12 conversion is disabled"sv;
        }
        config.d3d12_conversion = !params.rtx_hdr && !force_d3d11;
#endif

        core = d3d11::core_t::create(adapter.Get(), config, log_core_message);
        if (!core) {
          BOOST_LOG(error) << "PyroWave: encoder initialization failed"sv;
          return false;
        }
        BOOST_LOG(info) << "PyroWave encoder ready (Vulkan, D3D11 interop)"sv;
        return true;
      }

      img_ctx_t *open_image(platf::dxgi::img_d3d_t &img) {
        // Forget images the capture side has released.
        for (auto it = img_ctxs.begin(); it != img_ctxs.end();) {
          it = it->second.img_weak.expired() ? img_ctxs.erase(it) : std::next(it);
        }

        auto &ctx = img_ctxs[img.id];
        if (ctx.texture && ctx.capture_texture_identity.Get() == img.capture_texture.get()) {
          return &ctx;
        }

        ctx = {};
        ComPtr<ID3D11Device1> device1;
        HRESULT hr = core->device()->QueryInterface(IID_PPV_ARGS(&device1));
        if (SUCCEEDED(hr)) {
          hr = device1->OpenSharedResource1(img.encoder_texture_handle, IID_PPV_ARGS(&ctx.texture));
        }
        if (SUCCEEDED(hr)) {
          hr = ctx.texture.As(&ctx.mutex);
        }
        if (SUCCEEDED(hr)) {
          hr = core->device()->CreateShaderResourceView(ctx.texture.Get(), nullptr, &ctx.srv);
        }
        if (FAILED(hr)) {
          BOOST_LOG(error) << "PyroWave: opening the captured frame failed [0x"sv << util::hex(hr).to_string_view() << ']';
          img_ctxs.erase(img.id);
          return nullptr;
        }
        // Keep the object alive while its raw interface pointer is the cache
        // key, preventing address reuse from binding a replacement image to
        // this entry's previously opened shared texture.
        ctx.capture_texture_identity = img.capture_texture.get();
        ctx.img_weak = img.weak_from_this();
        return &ctx;
      }

      d3d11::transfer_e transfer_for(DXGI_FORMAT format) {
        const bool hdr = video::colorspace_is_hdr(params.colorspace);
        if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
          return hdr ? d3d11::transfer_e::pq : d3d11::transfer_e::linear_sdr;
        }
        if (hdr && !warned_unorm_hdr) {
          BOOST_LOG(warning) << "PyroWave: HDR stream with an SDR capture format; mapping SDR white to 100 nits"sv;
          warned_unorm_hdr = true;
        }
        return hdr ? d3d11::transfer_e::sdr_to_pq : d3d11::transfer_e::unorm;
      }

      int rotate_texture_steps() const {
        // Same convention as the vertex shaders of the other D3D11 converters.
        const auto base = std::dynamic_pointer_cast<platf::dxgi::display_base_t>(display);
        if (!base || base->display_rotation == DXGI_MODE_ROTATION_UNSPECIFIED) {
          return 0;
        }
        return -int(base->display_rotation - 1);
      }

      session_params_t params;
      std::shared_ptr<platf::display_t> display;
      d3d11::framing_params_t framing;
      policy::budget_t budget;
      std::map<std::uint32_t, img_ctx_t> img_ctxs;
      std::unique_ptr<d3d11::core_t> core;
#ifdef SUNSHINE_ENABLE_NV_TRUEHDR
      platf::rtx_hdr::runtime_t rtx_hdr_runtime;
      std::unique_ptr<platf::dxgi::nv_truehdr_t> truehdr;
      ComPtr<ID3D11Texture2D> truehdr_texture;
      ComPtr<ID3D11ShaderResourceView> truehdr_srv;
      std::string last_truehdr_mode;
#endif
      bool failed = false;
      bool warned_unorm_hdr = false;
      logging::min_max_avg_periodic_logger<double> encode_logger;
      logging::min_max_avg_periodic_logger<double> frame_size_logger;
      logging::min_max_avg_periodic_logger<double> padding_logger;
      logging::min_max_avg_periodic_logger<double> critical_logger;
      logging::min_max_avg_periodic_logger<double> encode_rate_logger;
      logging::min_max_avg_periodic_logger<std::size_t> budget_logger;
    };
  }  // namespace

  std::unique_ptr<encoder_t> make_encoder(const session_params_t &params, std::shared_ptr<platf::display_t> display) {
    if (params.framerate <= 0 || params.bitrate_kbps <= 0 || policy::max_frame_bytes(params.packetsize) == 0) {
      BOOST_LOG(error) << "PyroWave: invalid negotiated frame rate, bitrate or packet size"sv;
      return nullptr;
    }
    if (params.width <= 0 || params.height <= 0 || (!params.yuv444 && ((params.width & 1) || (params.height & 1)))) {
      BOOST_LOG(error) << "PyroWave: invalid stream size "sv << params.width << 'x' << params.height;
      return nullptr;
    }
    return std::make_unique<encoder_impl_t>(params, std::move(display));
  }

  bool probe(const std::optional<platf::adapter_id_t> &adapter, std::string &detail) {
    if (adapter) {
      LUID luid {};
      luid.HighPart = adapter->high_part;
      luid.LowPart = adapter->low_part;
      return d3d11::probe(&luid, detail);
    }
    return d3d11::probe(nullptr, detail);
  }
}  // namespace pyrowave::host

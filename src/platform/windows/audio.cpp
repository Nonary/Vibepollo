/**
 * @file src/platform/windows/audio.cpp
 * @brief Definitions for Windows audio capture.
 */
#define INITGUID

// standard includes
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

// platform includes
#include <WinSock2.h>
#include <Audioclient.h>
#include <avrt.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <newdev.h>
#include <roapi.h>
#include <synchapi.h>

// local includes
#include "audio_continuous_buffer.h"
#include "audio_visibility_recovery.h"
#include "misc.h"
#include "src/audio_endpoint_preference.h"
#include "src/audio_role_control.h"
#include "src/config.h"
#include "src/globals.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "utf_utils.h"

// Must be the last included file
// clang-format off
#include "PolicyConfig.h"
// clang-format on

DEFINE_PROPERTYKEY(PKEY_Device_DeviceDesc, 0xa45c254e, 0xdf1c, 0x4efd, 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0, 2);  // DEVPROP_TYPE_STRING
DEFINE_PROPERTYKEY(PKEY_Device_FriendlyName, 0xa45c254e, 0xdf1c, 0x4efd, 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0, 14);  // DEVPROP_TYPE_STRING
DEFINE_PROPERTYKEY(PKEY_DeviceInterface_FriendlyName, 0x026e516e, 0xb814, 0x414b, 0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22, 2);

#if defined(__x86_64) || defined(__x86_64__) || defined(__amd64) || defined(__amd64__) || defined(_M_AMD64)
  #define STEAM_DRIVER_SUBDIR L"x64"
#endif

namespace {

  constexpr auto SAMPLE_RATE = 48000;
#ifdef STEAM_DRIVER_SUBDIR
  constexpr auto STEAM_AUDIO_DRIVER_PATH = L"%CommonProgramFiles(x86)%\\Steam\\drivers\\Windows10\\" STEAM_DRIVER_SUBDIR L"\\SteamStreamingSpeakers.inf";
#endif

  constexpr auto waveformat_mask_stereo = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;

  constexpr auto waveformat_mask_surround51_with_backspeakers = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                                                                SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
                                                                SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;

  constexpr auto waveformat_mask_surround51_with_sidespeakers = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                                                                SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
                                                                SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;

  constexpr auto waveformat_mask_surround71 = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                                              SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
                                              SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT |
                                              SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;

  enum class sample_format_e {
    f32,
    s32,
    s24in32,
    s24,
    s16,
    _size,
  };

  constexpr WAVEFORMATEXTENSIBLE create_waveformat(sample_format_e sample_format, WORD channel_count, DWORD channel_mask) {
    WAVEFORMATEXTENSIBLE waveformat = {};

    switch (sample_format) {
      default:
      case sample_format_e::f32:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        waveformat.Format.wBitsPerSample = 32;
        waveformat.Samples.wValidBitsPerSample = 32;
        break;

      case sample_format_e::s32:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        waveformat.Format.wBitsPerSample = 32;
        waveformat.Samples.wValidBitsPerSample = 32;
        break;

      case sample_format_e::s24in32:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        waveformat.Format.wBitsPerSample = 32;
        waveformat.Samples.wValidBitsPerSample = 24;
        break;

      case sample_format_e::s24:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        waveformat.Format.wBitsPerSample = 24;
        waveformat.Samples.wValidBitsPerSample = 24;
        break;

      case sample_format_e::s16:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        waveformat.Format.wBitsPerSample = 16;
        waveformat.Samples.wValidBitsPerSample = 16;
        break;
    }

    static_assert((int) sample_format_e::_size == 5, "Unrecognized sample_format_e");

    waveformat.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    waveformat.Format.nChannels = channel_count;
    waveformat.Format.nSamplesPerSec = SAMPLE_RATE;

    waveformat.Format.nBlockAlign = waveformat.Format.nChannels * waveformat.Format.wBitsPerSample / 8;
    waveformat.Format.nAvgBytesPerSec = waveformat.Format.nSamplesPerSec * waveformat.Format.nBlockAlign;
    waveformat.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);

    waveformat.dwChannelMask = channel_mask;

    return waveformat;
  }

  using virtual_sink_waveformats_t = std::vector<WAVEFORMATEXTENSIBLE>;

  /**
   * @brief List of supported waveformats for an N-channel virtual audio device
   * @tparam channel_count Number of virtual audio channels
   * @returns std::vector<WAVEFORMATEXTENSIBLE>
   * @note The list of virtual formats returned are sorted in preference order and the first valid
   *       format will be used. All bits-per-sample options are listed because we try to match
   *       this to the default audio device. See also: set_format() below.
   */
  template<WORD channel_count>
  virtual_sink_waveformats_t create_virtual_sink_waveformats() {
    if constexpr (channel_count == 2) {
      auto channel_mask = waveformat_mask_stereo;
      // The 32-bit formats are a lower priority for stereo because using one will disable Dolby/DTS
      // spatial audio mode if the user enabled it on the Steam speaker.
      return {
        create_waveformat(sample_format_e::s24in32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s24, channel_count, channel_mask),
        create_waveformat(sample_format_e::s16, channel_count, channel_mask),
        create_waveformat(sample_format_e::f32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s32, channel_count, channel_mask),
      };
    } else if (channel_count == 6) {
      auto channel_mask1 = waveformat_mask_surround51_with_backspeakers;
      auto channel_mask2 = waveformat_mask_surround51_with_sidespeakers;
      return {
        create_waveformat(sample_format_e::f32, channel_count, channel_mask1),
        create_waveformat(sample_format_e::f32, channel_count, channel_mask2),
        create_waveformat(sample_format_e::s32, channel_count, channel_mask1),
        create_waveformat(sample_format_e::s32, channel_count, channel_mask2),
        create_waveformat(sample_format_e::s24in32, channel_count, channel_mask1),
        create_waveformat(sample_format_e::s24in32, channel_count, channel_mask2),
        create_waveformat(sample_format_e::s24, channel_count, channel_mask1),
        create_waveformat(sample_format_e::s24, channel_count, channel_mask2),
        create_waveformat(sample_format_e::s16, channel_count, channel_mask1),
        create_waveformat(sample_format_e::s16, channel_count, channel_mask2),
      };
    } else if (channel_count == 8) {
      auto channel_mask = waveformat_mask_surround71;
      return {
        create_waveformat(sample_format_e::f32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s24in32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s24, channel_count, channel_mask),
        create_waveformat(sample_format_e::s16, channel_count, channel_mask),
      };
    }
  }

  std::string waveformat_to_pretty_string(const WAVEFORMATEXTENSIBLE &waveformat) {
    std::string result = waveformat.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT ? "F" :
                         waveformat.SubFormat == KSDATAFORMAT_SUBTYPE_PCM        ? "S" :
                                                                                   "UNKNOWN";

    result += std::format("{} {} ", static_cast<int>(waveformat.Samples.wValidBitsPerSample), static_cast<int>(waveformat.Format.nSamplesPerSec));

    switch (waveformat.dwChannelMask) {
      case waveformat_mask_stereo:
        result += "2.0";
        break;

      case waveformat_mask_surround51_with_backspeakers:
        result += "5.1";
        break;

      case waveformat_mask_surround51_with_sidespeakers:
        result += "5.1 (sidespeakers)";
        break;

      case waveformat_mask_surround71:
        result += "7.1";
        break;

      default:
        result += std::format("{} channels (unrecognized)", static_cast<int>(waveformat.Format.nChannels));
        break;
    }

    return result;
  }

}  // namespace

using namespace std::literals;

namespace platf::audio {
  template<class T>
  void Release(T *p) {
    p->Release();
  }

  template<class T>
  void co_task_free(T *p) {
    CoTaskMemFree((LPVOID) p);
  }

  using device_enum_t = util::safe_ptr<IMMDeviceEnumerator, Release<IMMDeviceEnumerator>>;
  using device_t = util::safe_ptr<IMMDevice, Release<IMMDevice>>;
  using collection_t = util::safe_ptr<IMMDeviceCollection, Release<IMMDeviceCollection>>;
  using audio_client_t = util::safe_ptr<IAudioClient, Release<IAudioClient>>;
  using audio_capture_t = util::safe_ptr<IAudioCaptureClient, Release<IAudioCaptureClient>>;
  using wave_format_t = util::safe_ptr<WAVEFORMATEX, co_task_free<WAVEFORMATEX>>;
  using wstring_t = util::safe_ptr<WCHAR, co_task_free<WCHAR>>;
  using handle_t = util::safe_ptr_v2<void, BOOL, CloseHandle>;
  using policy_t = util::safe_ptr<IPolicyConfig, Release<IPolicyConfig>>;
  using prop_t = util::safe_ptr<IPropertyStore, Release<IPropertyStore>>;

  class co_init_t: public deinit_t {
  public:
    co_init_t() {
      CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_SPEED_OVER_MEMORY);
    }

    ~co_init_t() override {
      CoUninitialize();
    }
  };

  class prop_var_t {
  public:
    prop_var_t() {
      PropVariantInit(&prop);
    }

    ~prop_var_t() {
      PropVariantClear(&prop);
    }

    PROPVARIANT prop;
  };

  /**
   * @brief Path of the marker recording an in-flight endpoint visibility change.
   *
   * The marker is created before Steam Streaming Speakers is hidden and removed
   * only after the endpoint is visible again. Endpoint visibility is persisted
   * device state: if the process dies between the hide and the show, the
   * endpoint stays hidden across reboots and DEVICE_STATE_ACTIVE enumeration
   * can never find it again, so the marker is the only record that Vibepollo
   * owns the hidden state and must restore it.
   */
  static std::filesystem::path visibility_marker_path() {
    return platf::appdata() / "steam_audio_visibility_recovery.txt";
  }

  static bool visibility_marker_present() {
    std::error_code ec;
    return std::filesystem::exists(visibility_marker_path(), ec);
  }

  static bool write_visibility_marker(const std::wstring &device_id) {
    try {
      std::ofstream file {visibility_marker_path(), std::ios::binary | std::ios::trunc};
      if (!file) {
        return false;
      }
      file << visibility_recovery::make_marker(utf_utils::to_utf8(device_id));
      file.flush();
      return file.good();
    } catch (...) {
      return false;
    }
  }

  static void clear_visibility_marker() {
    std::error_code ec;
    std::filesystem::remove(visibility_marker_path(), ec);
  }

  static std::optional<std::wstring> read_visibility_marker_id() {
    try {
      std::ifstream file {visibility_marker_path(), std::ios::binary};
      if (!file) {
        return std::nullopt;
      }
      const std::string content {std::istreambuf_iterator<char> {file}, std::istreambuf_iterator<char> {}};
      auto id = visibility_recovery::parse_marker(content);
      if (!id) {
        return std::nullopt;
      }
      return utf_utils::from_utf8(*id);
    } catch (...) {
      return std::nullopt;
    }
  }

  /**
   * @brief Whether process shutdown has started.
   *
   * Hiding an endpoint while the process is going down risks dying between the
   * hide and the matching show, leaving the endpoint hidden across reboots.
   */
  static bool process_shutdown_in_progress() {
    if (!mail::man) {
      return false;
    }
    try {
      auto shutdown_event = mail::man->event<bool>(mail::shutdown);
      return shutdown_event && shutdown_event->peek();
    } catch (...) {
      return false;
    }
  }

  struct format_t {
    WORD channel_count;
    std::string name;
    int capture_waveformat_channel_mask;
    virtual_sink_waveformats_t virtual_sink_waveformats;
  };

  const std::array<const format_t, 3> formats = {
    format_t {
      2,
      "Stereo",
      waveformat_mask_stereo,
      create_virtual_sink_waveformats<2>(),
    },
    format_t {
      6,
      "Surround 5.1",
      waveformat_mask_surround51_with_backspeakers,
      create_virtual_sink_waveformats<6>(),
    },
    format_t {
      8,
      "Surround 7.1",
      waveformat_mask_surround71,
      create_virtual_sink_waveformats<8>(),
    },
  };

  audio_client_t make_audio_client(device_t &device, const format_t &format) {
    audio_client_t audio_client;
    auto status = device->Activate(
      IID_IAudioClient,
      CLSCTX_ALL,
      nullptr,
      (void **) &audio_client
    );

    if (FAILED(status)) {
      BOOST_LOG(error) << "Couldn't activate Device: [0x"sv << util::hex(status).to_string_view() << ']';

      return nullptr;
    }

    WAVEFORMATEXTENSIBLE capture_waveformat =
      create_waveformat(sample_format_e::f32, format.channel_count, format.capture_waveformat_channel_mask);

    {
      wave_format_t mixer_waveformat;
      status = audio_client->GetMixFormat(&mixer_waveformat);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't get mix format for audio device: [0x"sv << util::hex(status).to_string_view() << ']';
        return nullptr;
      }

      // Prefer the native channel layout of captured audio device when channel counts match
      if (mixer_waveformat->nChannels == format.channel_count &&
          mixer_waveformat->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
          mixer_waveformat->cbSize >= 22) {
        auto waveformatext_pointer = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(mixer_waveformat.get());
        capture_waveformat.dwChannelMask = waveformatext_pointer->dwChannelMask;
      }

      BOOST_LOG(info) << "Audio mixer format is "sv << mixer_waveformat->wBitsPerSample << "-bit, "sv
                      << mixer_waveformat->nSamplesPerSec << " Hz, "sv
                      << ((mixer_waveformat->nSamplesPerSec != 48000) ? "will be resampled to 48000 by Windows"sv : "no resampling needed"sv);
    }

    status = audio_client->Initialize(
      AUDCLNT_SHAREMODE_SHARED,
      AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,  // Enable automatic resampling to 48 KHz
      0,
      0,
      (LPWAVEFORMATEX) &capture_waveformat,
      nullptr
    );

    if (status) {
      BOOST_LOG(error) << "Couldn't initialize audio client for ["sv << format.name << "]: [0x"sv << util::hex(status).to_string_view() << ']';
      return nullptr;
    }

    BOOST_LOG(info) << "Audio capture format is "sv << logging::bracket(waveformat_to_pretty_string(capture_waveformat));

    return audio_client;
  }

  device_t default_device(device_enum_t &device_enum, ERole role = eConsole) {
    device_t device;
    HRESULT status;
    status = device_enum->GetDefaultAudioEndpoint(
      eRender,
      role,
      &device
    );

    if (FAILED(status)) {
      BOOST_LOG(error) << "Couldn't get default audio endpoint [0x"sv << util::hex(status).to_string_view() << ']';

      return nullptr;
    }

    return device;
  }

  using role_policy_t = ::audio::role_control_t<ERole, static_cast<std::size_t>(ERole_enum_count)>;
  using role_device_ids_t = role_policy_t::ids_t;
  using pending_role_restore_t = role_policy_t::pending_t;
  using pending_role_restores_t = role_policy_t::pending_list_t;
  using pending_role_restore_handoff_t = role_policy_t::handoff_t;

  constexpr std::size_t role_index(ERole role) {
    return static_cast<std::size_t>(role);
  }

  /**
   * @brief Lightweight IMMNotificationClient that signals a Win32 Event
   * when a non-ignored audio device becomes active or is added.
   * Used by reset_default_device() to wait for device arrival.
   */
  class device_arrival_notification_t: public ::IMMNotificationClient {
  public:
    /**
     * @param ignored_device_id Device ID to ignore in notifications (e.g., Steam Streaming Speakers).
     */
    explicit device_arrival_notification_t(const std::wstring &ignored_device_id):
        ignored_id(ignored_device_id) {
      arrival_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      if (!arrival_event) {
        BOOST_LOG(warning) << "Failed to create device arrival event"sv;
      }
    }

    ~device_arrival_notification_t() {
      if (arrival_event) {
        CloseHandle(arrival_event);
      }
    }

    ULONG STDMETHODCALLTYPE AddRef() { return 1; }
    ULONG STDMETHODCALLTYPE Release() { return 1; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, VOID **ppvInterface) {
      if (IID_IUnknown == riid) {
        AddRef();
        *ppvInterface = (IUnknown *) this;
        return S_OK;
      } else if (__uuidof(IMMNotificationClient) == riid) {
        AddRef();
        *ppvInterface = (IMMNotificationClient *) this;
        return S_OK;
      } else {
        *ppvInterface = nullptr;
        return E_NOINTERFACE;
      }
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) { return S_OK; }

    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR pwstrDeviceId) {
      if (arrival_event && !is_ignored(pwstrDeviceId)) {
        SetEvent(arrival_event);
      }
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR pwstrDeviceId, DWORD dwNewState) {
      if (dwNewState == DEVICE_STATE_ACTIVE && arrival_event && !is_ignored(pwstrDeviceId)) {
        SetEvent(arrival_event);
      }
      return S_OK;
    }

    /**
     * @brief Wait for the arrival event to be signaled.
     * @param timeout_ms Maximum time to wait in milliseconds.
     * @return true if signaled, false on timeout.
     */
    bool wait(HANDLE cancel_event, DWORD timeout_ms) {
      if (!arrival_event) {
        if (cancel_event) {
          WaitForSingleObject(cancel_event, timeout_ms);
        } else {
          Sleep(timeout_ms);
        }
        return false;
      }

      HANDLE wait_handles[2] {arrival_event, cancel_event};
      DWORD handle_count = cancel_event ? 2 : 1;
      auto result = WaitForMultipleObjects(handle_count, wait_handles, FALSE, timeout_ms);
      if (result == WAIT_OBJECT_0) {
        ResetEvent(arrival_event);
        return true;
      }
      return false;
    }

  private:
    bool is_ignored(LPCWSTR device_id) const {
      return device_id && !ignored_id.empty() && ignored_id == device_id;
    }

    HANDLE arrival_event = nullptr;
    std::wstring ignored_id;
  };

  class audio_notification_t: public ::IMMNotificationClient {
  public:
    audio_notification_t() {
    }

    // IUnknown implementation (unused by IMMDeviceEnumerator)
    ULONG STDMETHODCALLTYPE AddRef() {
      return 1;
    }

    ULONG STDMETHODCALLTYPE Release() {
      return 1;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, VOID **ppvInterface) {
      if (IID_IUnknown == riid) {
        AddRef();
        *ppvInterface = (IUnknown *) this;
        return S_OK;
      } else if (__uuidof(IMMNotificationClient) == riid) {
        AddRef();
        *ppvInterface = (IMMNotificationClient *) this;
        return S_OK;
      } else {
        *ppvInterface = nullptr;
        return E_NOINTERFACE;
      }
    }

    // IMMNotificationClient
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR pwstrDeviceId) {
      if (flow == eRender) {
        default_render_device_changed_flag.store(true);
      }
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR pwstrDeviceId) {
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR pwstrDeviceId) {
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(
      LPCWSTR pwstrDeviceId,
      DWORD dwNewState
    ) {
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(
      LPCWSTR pwstrDeviceId,
      const PROPERTYKEY key
    ) {
      return S_OK;
    }

    /**
     * @brief Checks if the default rendering device changed and resets the change flag
     * @return `true` if the device changed since last call
     */
    bool check_default_render_device_changed() {
      return default_render_device_changed_flag.exchange(false);
    }

  private:
    std::atomic_bool default_render_device_changed_flag;
  };

  // COM owns a reference while registered. Notifications only publish state;
  // the capture thread owns all PCM changes.
  // final: Release() deletes through this exact type, so no derived destructor can be skipped.
  class endpoint_mute_callback_t final: public IAudioEndpointVolumeCallback {
  public:
    std::atomic<std::uint64_t> state {1};  // fail closed until GetMute succeeds

    void publish(bool muted) {
      auto old = state.load();
      while (bool(old & 1) != muted &&
             !state.compare_exchange_weak(old, ((old + 2) & ~std::uint64_t(1)) | muted)) {}
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
      if (!out) {
        return E_POINTER;
      }
      *out = nullptr;
      if (iid != __uuidof(IUnknown) && iid != __uuidof(IAudioEndpointVolumeCallback)) {
        return E_NOINTERFACE;
      }
      *out = static_cast<IAudioEndpointVolumeCallback *>(this);
      AddRef();
      return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override {
      auto remaining = --references;
      if (!remaining) {
        delete this;
      }
      return remaining;
    }
    HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA data) override {
      if (!data) {
        return E_POINTER;
      }
      publish(data->bMuted != FALSE);
      return S_OK;
    }

  private:
    std::atomic<ULONG> references {1};
  };

  class mic_wasapi_t: public mic_t {
  public:
    capture_e sample(std::vector<float> &sample_out) override {
      auto mute_status = refresh_mute();
      if (mute_status != capture_e::ok) {
        return mute_status;
      }
      if (continuous_buffer) {
        while (true) {
          auto now = qpc_time();
          if (now < 0) {
            return capture_e::error;
          }
          continuous_buffer->advance(now);
          // Drain before synthesizing silence, even after a timeout: an event
          // may be late or coalesced while a packet is already available.
          auto result = _fill_buffer(0);
          if (result != capture_e::ok && result != capture_e::timeout) {
            return result;
          }
          now = qpc_time();
          if (now < 0) {
            return capture_e::error;
          }
          continuous_buffer->advance(now);
          if (continuous_buffer->take(now, sample_out)) {
            return finish_sample(sample_out);
          }
          auto wait = std::min<DWORD>(default_latency_ms, continuous_buffer->wait_ms(now));
          result = _fill_buffer(wait);
          if (result != capture_e::ok && result != capture_e::timeout) {
            return result;
          }
        }
      }

      auto sample_size = sample_out.size();

      // Refill the sample buffer if needed
      while (static_cast<std::size_t>(sample_buf_pos - std::begin(sample_buf)) < sample_size) {
        auto capture_result = _fill_buffer(default_latency_ms);
        if (capture_result != capture_e::ok) {
          return capture_result;
        }
      }

      // Fill the output buffer with samples
      std::copy_n(std::begin(sample_buf), sample_size, std::begin(sample_out));

      // Move any excess samples to the front of the buffer
      std::move(&sample_buf[sample_size], sample_buf_pos, std::begin(sample_buf));
      sample_buf_pos -= sample_size;

      return finish_sample(sample_out);
    }

    int init(std::uint32_t sample_rate, std::uint32_t frame_size, std::uint32_t channels_out, bool continuous, const std::wstring &capture_device_id) {
      audio_event.reset(CreateEventA(nullptr, FALSE, FALSE, nullptr));
      if (!audio_event) {
        BOOST_LOG(error) << "Couldn't create Event handle"sv;

        return -1;
      }

      HRESULT status;

      status = CoCreateInstance(
        CLSID_MMDeviceEnumerator,
        nullptr,
        CLSCTX_ALL,
        IID_IMMDeviceEnumerator,
        (void **) &device_enum
      );

      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't create Device Enumerator [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      status = device_enum->RegisterEndpointNotificationCallback(&endpt_notification);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't register endpoint notification [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      follow_default_device = capture_device_id.empty();
      device_t device;
      if (follow_default_device) {
        device = default_device(device_enum);
      } else {
        status = device_enum->GetDevice(capture_device_id.c_str(), &device);
        if (FAILED(status)) {
          BOOST_LOG(error) << "Couldn't open selected audio endpoint [0x"sv << util::hex(status).to_string_view() << ']';
          return -1;
        }
      }
      if (!device) {
        return -1;
      }

      // Match the adapter identity, including renamed Steam endpoints. Local
      // physical speakers may intentionally be muted during remote listening.
      prop_t properties;
      status = device->OpenPropertyStore(STGM_READ, &properties);
      if (FAILED(status)) {
        return -1;
      }
      PROPVARIANT adapter;
      PropVariantInit(&adapter);
      status = properties->GetValue(PKEY_DeviceInterface_FriendlyName, &adapter);
      bool steam = SUCCEEDED(status) && adapter.vt == VT_LPWSTR && adapter.pwszVal &&
                   std::wcscmp(adapter.pwszVal, L"Steam Streaming Speakers") == 0;
      PropVariantClear(&adapter);
      if (FAILED(status)) {
        return -1;
      }
      if (steam) {
        status = device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void **) &endpoint_volume);
        if (FAILED(status)) {
          return -1;
        }
        mute_callback.reset(new endpoint_mute_callback_t());
        status = endpoint_volume->RegisterControlChangeNotify(mute_callback.get());
        if (FAILED(status)) {
          return -1;
        }
        mute_registered = true;
        if (refresh_mute() != capture_e::ok) {
          return -1;
        }
        BOOST_LOG(info) << "Honoring captured Steam endpoint mute";
      }

      for (const auto &format : formats) {
        if (format.channel_count != channels_out) {
          BOOST_LOG(debug) << "Skipping audio format ["sv << format.name << "] with channel count ["sv
                           << format.channel_count << " != "sv << channels_out << ']';
          continue;
        }

        BOOST_LOG(debug) << "Trying audio format ["sv << format.name << ']';
        audio_client = make_audio_client(device, format);

        if (audio_client) {
          BOOST_LOG(debug) << "Found audio format ["sv << format.name << ']';
          channels = channels_out;
          break;
        }
      }

      if (!audio_client) {
        BOOST_LOG(error) << "Couldn't find supported format for audio"sv;
        return -1;
      }

      REFERENCE_TIME default_latency = 100000;
      status = audio_client->GetDevicePeriod(&default_latency, nullptr);
      if (FAILED(status) || default_latency <= 0) {
        BOOST_LOG(error) << "Couldn't acquire the audio device period";
        return -1;
      }
      default_latency_ms = static_cast<DWORD>(std::clamp<REFERENCE_TIME>((default_latency + 9999) / 10000, 1, 1000));

      std::uint32_t frames;
      status = audio_client->GetBufferSize(&frames);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't acquire the number of audio frames [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      // *2 --> needs to fit double
      sample_buf = util::buffer_t<float> {std::max(frames, frame_size) * 2 * channels_out};
      sample_buf_pos = std::begin(sample_buf);

      status = audio_client->GetService(IID_IAudioCaptureClient, (void **) &audio_capture);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't initialize audio capture client [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      status = audio_client->SetEventHandle(audio_event.get());
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't set event handle [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      {
        DWORD task_index = 0;
        mmcss_task_handle = AvSetMmThreadCharacteristics("Pro Audio", &task_index);
        if (!mmcss_task_handle) {
          BOOST_LOG(error) << "Couldn't associate audio capture thread with Pro Audio MMCSS task [0x" << util::hex(GetLastError()).to_string_view() << ']';
        }
      }

      if (continuous) {
        auto origin = qpc_time();
        if (origin < 0) {
          return -1;
        }
        auto device_frames = static_cast<std::uint32_t>((default_latency * sample_rate + 9999999) / 10000000);
        continuous_buffer.emplace(sample_rate, channels_out, frame_size, device_frames, origin);
      }

      status = audio_client->Start();
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't start recording [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      return 0;
    }

    ~mic_wasapi_t() override {
      if (mute_registered) {
        endpoint_volume->UnregisterControlChangeNotify(mute_callback.get());
      }
      if (device_enum) {
        device_enum->UnregisterEndpointNotificationCallback(&endpt_notification);
      }

      if (audio_client) {
        audio_client->Stop();
      }

      if (mmcss_task_handle) {
        AvRevertMmThreadCharacteristics(mmcss_task_handle);
      }
    }

  private:
    capture_e refresh_mute() {
      if (!endpoint_volume) {
        return capture_e::ok;
      }
      // CAS keeps a notification arriving during GetMute from being overwritten
      // by an older query result. Polling also detects endpoint invalidation.
      auto before = mute_callback->state.load();
      BOOL muted;
      auto status = endpoint_volume->GetMute(&muted);
      if (FAILED(status)) {
        BOOST_LOG(warning) << "Couldn't read captured endpoint mute [0x" << util::hex(status).to_string_view() << ']';
        return status == AUDCLNT_E_DEVICE_INVALIDATED ? capture_e::reinit : capture_e::error;
      }
      auto next = bool(before & 1) == (muted != FALSE) ? before :
                  ((before + 2) & ~std::uint64_t(1)) | (muted != FALSE);
      mute_callback->state.compare_exchange_strong(before, next);
      auto state = mute_callback->state.load();
      endpoint_muted = state & 1;
      if (state != mute_state) {
        // Preserve frame positions and pacing, but erase audio on both edges,
        // including mute/unmute pairs occurring between capture calls.
        if (continuous_buffer) {
          continuous_buffer->silence();
        }
        if (sample_buf_pos) {
          std::fill(std::begin(sample_buf), sample_buf_pos, 0.0f);
        }
        mute_state = state;
      }
      return capture_e::ok;
    }

    capture_e finish_sample(std::vector<float> &output) {
      auto previous = mute_state;
      auto status = refresh_mute();
      if (status != capture_e::ok) {
        return status;
      }
      if (endpoint_muted || previous != mute_state) {
        std::fill(output.begin(), output.end(), 0.0f);
      }
      return capture_e::ok;
    }

    static std::int64_t qpc_time() {
      LARGE_INTEGER counter, frequency;
      if (!QueryPerformanceCounter(&counter) || !QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) {
        return -1;
      }
      return (counter.QuadPart / frequency.QuadPart) * 10000000 +
             (counter.QuadPart % frequency.QuadPart) * 10000000 / frequency.QuadPart;
    }

    capture_e _fill_buffer(DWORD timeout_ms) {
      HRESULT status;

      // Total number of samples
      struct sample_aligned_t {
        std::uint32_t uninitialized;
        float *samples;
      } sample_aligned;

      // number of samples / number of channels
      struct block_aligned_t {
        std::uint32_t audio_sample_size;
      } block_aligned;

      // Check if the default audio device has changed
      if (follow_default_device && endpt_notification.check_default_render_device_changed()) {
        // Invoke the audio_control_t's callback if it wants one
        if (default_endpt_changed_cb) {
          (*default_endpt_changed_cb)();
        }

        // Reinitialize to pick up the new default device
        return capture_e::reinit;
      }

      status = WaitForSingleObjectEx(audio_event.get(), timeout_ms, FALSE);
      switch (status) {
        case WAIT_OBJECT_0:
          break;
        case WAIT_TIMEOUT:
          // A timed-out event does not prove the capture queue is empty.
          break;
        default:
          BOOST_LOG(error) << "Couldn't wait for audio event: [0x"sv << util::hex(status).to_string_view() << ']';
          return capture_e::error;
      }

      std::uint32_t packet_size {};
      bool captured = false;
      for (
        status = audio_capture->GetNextPacketSize(&packet_size);
        SUCCEEDED(status) && packet_size > 0;
        status = audio_capture->GetNextPacketSize(&packet_size)
      ) {
        DWORD buffer_flags;
        UINT64 device_position = 0;
        UINT64 packet_qpc = 0;
        status = audio_capture->GetBuffer(
          (BYTE **) &sample_aligned.samples,
          &block_aligned.audio_sample_size,
          &buffer_flags,
          &device_position,
          &packet_qpc
        );

        switch (status) {
          case S_OK:
            break;
          case AUDCLNT_E_DEVICE_INVALIDATED:
            return capture_e::reinit;
          default:
            BOOST_LOG(error) << "Couldn't capture audio [0x"sv << util::hex(status).to_string_view() << ']';
            return capture_e::error;
        }

        auto mute_status = refresh_mute();
        if (mute_status != capture_e::ok) {
          audio_capture->ReleaseBuffer(block_aligned.audio_sample_size);
          return mute_status;
        }
        bool silent = endpoint_muted || (buffer_flags & AUDCLNT_BUFFERFLAGS_SILENT);
        captured = true;
        if (buffer_flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) {
          BOOST_LOG(debug) << "Audio capture signaled buffer discontinuity";
        }

        if (continuous_buffer) {
          auto valid = !(buffer_flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) &&
                       packet_qpc <= static_cast<UINT64>(INT64_MAX) &&
                       continuous_buffer->put(static_cast<std::int64_t>(packet_qpc), device_position, block_aligned.audio_sample_size,
                                              sample_aligned.samples, silent,
                                              buffer_flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY);
          audio_capture->ReleaseBuffer(block_aligned.audio_sample_size);
          if (!valid && !timestamp_warning_logged) {
            // An uncertain timestamp is not endpoint invalidation. Keep the
            // output clock running with silence until a locatable packet
            // arrives, rather than repeatedly restarting a healthy endpoint.
            BOOST_LOG(warning) << "Ignoring audio packets with invalid capture timestamps";
            timestamp_warning_logged = true;
          }
          continue;
        }

        sample_aligned.uninitialized = std::end(sample_buf) - sample_buf_pos;
        auto n = std::min(sample_aligned.uninitialized, block_aligned.audio_sample_size * channels);

        if (n < block_aligned.audio_sample_size * channels) {
          BOOST_LOG(warning) << "Audio capture buffer overflow";
        }

        if (silent) {
          std::fill_n(sample_buf_pos, n, 0);
        } else {
          std::copy_n(sample_aligned.samples, n, sample_buf_pos);
        }

        sample_buf_pos += n;

        audio_capture->ReleaseBuffer(block_aligned.audio_sample_size);
      }

      if (status == AUDCLNT_E_DEVICE_INVALIDATED) {
        return capture_e::reinit;
      }

      if (FAILED(status)) {
        return capture_e::error;
      }

      return captured ? capture_e::ok : capture_e::timeout;
    }

  public:
    handle_t audio_event;

    device_enum_t device_enum;
    device_t device;
    audio_client_t audio_client;
    audio_capture_t audio_capture;

    audio_notification_t endpt_notification;
    std::optional<std::function<void()>> default_endpt_changed_cb;

    DWORD default_latency_ms = 10;

    util::buffer_t<float> sample_buf;
    float *sample_buf_pos = nullptr;
    util::safe_ptr<IAudioEndpointVolume, Release<IAudioEndpointVolume>> endpoint_volume;
    util::safe_ptr<endpoint_mute_callback_t, Release<endpoint_mute_callback_t>> mute_callback;
    bool mute_registered = false;
    bool endpoint_muted = false;
    std::uint64_t mute_state = 0;
    int channels;
    std::optional<audio_detail::continuous_buffer_t> continuous_buffer;
    bool timestamp_warning_logged = false;
    bool follow_default_device = true;

    HANDLE mmcss_task_handle = nullptr;
  };

  class audio_control_t: public ::platf::audio_control_t {
  public:
    audio_control_t(): roles_ {role_registry(), {
      [this] { return current_default_device_ids(); },
      [this](ERole role, const std::wstring &id) { return static_cast<long>(policy->SetDefaultEndpoint(id.c_str(), role)); },
      [this](const std::wstring &id) -> std::optional<std::wstring> {
        const auto matches = preferred_device_match_list(id);
        if (!matches) {
          return std::nullopt;
        }
        const auto endpoint = find_device_id(*matches);
        return endpoint ? std::make_optional(endpoint->second) : std::nullopt;
      },
      [](std::jthread worker) { retire_pending_restore_task(std::move(worker)); },
      [](const std::wstring &steam, pending_role_restores_t roles, std::uint64_t epoch) {
        start_pending_role_restore_task(steam, std::move(roles), epoch);
      },
      [](std::uint64_t epoch) { clear_pending_preferred_restore_for_assignment(epoch); },
      [](ERole role, long status) {
        BOOST_LOG(warning) << "Couldn't assign/restore audio endpoint for role [" << static_cast<int>(role)
                           << "]: 0x" << util::hex(status).to_string_view();
      },
    }} {}

    std::optional<sink_t> sink_info() override {
      sink_t sink;

      // Capture each render role before the virtual sink replaces them. The
      // console path below retains its existing pending-restore behavior.
      auto default_device_ids = current_default_device_ids();
      auto &host_id = default_device_ids[role_index(eConsole)];
      if (host_id.empty()) {
        return std::nullopt;
      }

      auto matched_steam = find_device_id(match_steam_speakers());
      if (matched_steam && host_id == matched_steam->second) {
        auto pending_preferred_id = pending_preferred_restore_id();
        if (pending_preferred_id) {
          host_id = *pending_preferred_id;
        }
      } else {
        clear_pending_preferred_restore();
      }

      sink.host = utf_utils::to_utf8(host_id.c_str());
      auto preferred_device_ids = unavailable_preferred_device_ids(
        default_device_ids,
        matched_steam ? matched_steam->second : std::wstring {}
      );
      // Pre-populate the restore-cache so we have property snapshots even if
      // the device disappears before reset_default_device runs.
      for (std::size_t x = 0; x < default_device_ids.size(); ++x) {
        for (const auto *device_id : {&default_device_ids[x], &preferred_device_ids[x]}) {
          if (!device_id->empty()) {
            (void) preferred_device_match_list(*device_id);
          }
        }
      }
      roles_.capture(std::move(default_device_ids), std::move(preferred_device_ids));

      // Prepare to search for the device_id of the virtual audio sink device,
      // this device can be either user-configured or
      // the Steam Streaming Speakers we use by default.
      match_fields_list_t match_list;
      if (config::audio.virtual_sink.empty()) {
        match_list = match_steam_speakers();
      } else {
        match_list = match_all_fields(utf_utils::from_utf8(config::audio.virtual_sink));
      }

      // Search for the virtual audio sink device currently present in the system.
      auto matched = find_device_id(match_list);
      if (matched) {
        // Prepare to fill virtual audio sink names with device_id.
        auto device_id = utf_utils::to_utf8(matched->second);
        // Also prepend format name (basically channel layout at the moment)
        // because we don't want to extend the platform interface.
        sink.null = std::make_optional(sink_t::null_t {
          "virtual-"s + formats[0].name + device_id,
          "virtual-"s + formats[1].name + device_id,
          "virtual-"s + formats[2].name + device_id,
        });
      } else if (!config::audio.virtual_sink.empty()) {
        BOOST_LOG(warning) << "Couldn't find the specified virtual audio sink " << config::audio.virtual_sink;
      }

      return sink;
    }

    bool is_sink_available(const std::string &sink) override {
      const auto match_list = match_all_fields(utf_utils::from_utf8(sink));
      const auto matched = find_device_id(match_list);
      return static_cast<bool>(matched);
    }

    /**
     * @brief Extract virtual audio sink information possibly encoded in the sink name.
     * @param sink The sink name
     * @return A pair of device_id and format reference if the sink name matches
     *         our naming scheme for virtual audio sinks, `std::nullopt` otherwise.
     */
    std::optional<std::pair<std::wstring, std::reference_wrapper<const format_t>>> extract_virtual_sink_info(const std::string &sink) {
      // Encoding format:
      // [virtual-(format name)]device_id
      std::string current = sink;
      auto prefix = "virtual-"sv;
      if (current.find(prefix) == 0) {
        current = current.substr(prefix.size(), current.size() - prefix.size());

        for (const auto &format : formats) {
          auto &name = format.name;
          if (current.find(name) == 0) {
            auto device_id = utf_utils::from_utf8(current.substr(name.size(), current.size() - name.size()));
            return std::make_pair(device_id, std::reference_wrapper(format));
          }
        }
      }

      return std::nullopt;
    }

    std::unique_ptr<mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, bool continuous_audio, [[maybe_unused]] bool host_audio_enabled) override {
      auto mic = std::make_unique<mic_wasapi_t>();

      if (mic->init(sample_rate, frame_size, channels, continuous_audio, capture_device_id)) {
        return nullptr;
      }

      if (config::audio.keep_default) {
        // If this is a virtual sink, set a callback that will change the sink back if it's changed
        auto virtual_sink_info = extract_virtual_sink_info(assigned_sink);
        if (virtual_sink_info) {
          mic->default_endpt_changed_cb = [this] {
            BOOST_LOG(info) << "Resetting sink to ["sv << assigned_sink << "] after default changed";
            set_sink(assigned_sink);
          };
        }
      }

      return mic;
    }

    /**
     * If the requested sink is a virtual sink, meaning no speakers attached to
     * the host, then we can seamlessly set the format to stereo and surround sound.
     *
     * Any virtual sink detected will be prefixed by:
     *    virtual-(format name)
     * If it doesn't contain that prefix, then the format will not be changed
     */
    std::optional<std::wstring> set_format(const std::string &sink) {
      if (sink.empty()) {
        return std::nullopt;
      }

      auto virtual_sink_info = extract_virtual_sink_info(sink);

      if (!virtual_sink_info) {
        // Sink name does not begin with virtual-(format name), hence it's not a virtual sink
        // and we don't want to change playback format of the corresponding device.
        // Also need to perform matching, sink name is not necessarily device_id in this case.
        auto matched = find_device_id(match_all_fields(utf_utils::from_utf8(sink)));
        if (matched) {
          return matched->second;
        } else {
          BOOST_LOG(error) << "Couldn't find audio sink " << sink;
          return std::nullopt;
        }
      }

      // When switching to a Steam virtual speaker device, try to retain the bit depth of the
      // default audio device. Switching from a 16-bit device to a 24-bit one has been known to
      // cause glitches for some users.
      int wanted_bits_per_sample = 32;
      auto current_default_dev = default_device(device_enum);
      if (current_default_dev) {
        audio::prop_t prop;
        prop_var_t current_device_format;

        if (SUCCEEDED(current_default_dev->OpenPropertyStore(STGM_READ, &prop)) && SUCCEEDED(prop->GetValue(PKEY_AudioEngine_DeviceFormat, &current_device_format.prop))) {
          auto *format = (WAVEFORMATEXTENSIBLE *) current_device_format.prop.blob.pBlobData;
          wanted_bits_per_sample = format->Samples.wValidBitsPerSample;
          BOOST_LOG(info) << "Virtual audio device will use "sv << wanted_bits_per_sample << "-bit to match default device"sv;
        }
      }

      auto &device_id = virtual_sink_info->first;
      auto &waveformats = virtual_sink_info->second.get().virtual_sink_waveformats;
      for (const auto &waveformat : waveformats) {
        // We're using completely undocumented and unlisted API,
        // better not pass objects without copying them first.
        auto device_id_copy = device_id;
        auto waveformat_copy = waveformat;
        auto waveformat_copy_pointer = reinterpret_cast<WAVEFORMATEX *>(&waveformat_copy);

        if (wanted_bits_per_sample != waveformat.Samples.wValidBitsPerSample) {
          continue;
        }

        WAVEFORMATEXTENSIBLE p {};
        if (SUCCEEDED(policy->SetDeviceFormat(device_id_copy.c_str(), waveformat_copy_pointer, (WAVEFORMATEX *) &p))) {
          BOOST_LOG(info) << "Changed virtual audio sink format to " << logging::bracket(waveformat_to_pretty_string(waveformat));
          return device_id;
        }
      }

      BOOST_LOG(error) << "Couldn't set virtual audio sink waveformat";
      return std::nullopt;
    }

    int set_capture_sink(const std::string &sink) override {
      auto matched = find_device_id(match_all_fields(utf_utils::from_utf8(sink)));
      if (!matched) {
        BOOST_LOG(error) << "Couldn't find audio sink " << sink;
        return -1;
      }
      capture_device_id = matched->second;
      return 0;
    }

    int set_sink(const std::string &sink) override {
      auto device_id = set_format(sink);
      if (!device_id) {
        return -1;
      }
      const auto failure = roles_.assign(*device_id);
      if (roles_.assignment_active() && !failure) {
        std::scoped_lock lock(pending_restore_mutex_ref());
        if (policy_assignment_epoch_ref() == roles_.assignment_epoch()) assigned_sink = sink;
      }
      return failure;
    }

    int restore_sink(const std::string &) override {
      return roles_.restore();
    }

    enum class match_field_e {
      device_id,  ///< Match device_id
      device_friendly_name,  ///< Match endpoint friendly name
      adapter_friendly_name,  ///< Match adapter friendly name
      device_description,  ///< Match endpoint description
    };

    using match_fields_list_t = std::vector<std::pair<match_field_e, std::wstring>>;
    using matched_field_t = std::pair<match_field_e, std::wstring>;

    audio_control_t::match_fields_list_t match_steam_speakers() {
      return {
        {match_field_e::adapter_friendly_name, L"Steam Streaming Speakers"}
      };
    }

    audio_control_t::match_fields_list_t match_all_fields(const std::wstring &name) {
      return {
        {match_field_e::device_id, name},  // {0.0.0.00000000}.{29dd7668-45b2-4846-882d-950f55bf7eb8}
        {match_field_e::device_friendly_name, name},  // Digital Audio (S/PDIF) (High Definition Audio Device)
        {match_field_e::device_description, name},  // Digital Audio (S/PDIF)
        {match_field_e::adapter_friendly_name, name},  // High Definition Audio Device
      };
    }

    static std::mutex &preferred_restore_cache_mutex_ref() {
      static std::mutex mutex;
      return mutex;
    }

    static std::unordered_map<std::wstring, match_fields_list_t> &preferred_restore_cache_ref() {
      static std::unordered_map<std::wstring, match_fields_list_t> cache;
      return cache;
    }

    static std::wstring &pending_preferred_restore_id_ref() {
      static std::wstring id;
      return id;
    }

    static std::optional<std::wstring> pending_preferred_restore_id() {
      std::lock_guard lock {preferred_restore_cache_mutex_ref()};
      const auto &id = pending_preferred_restore_id_ref();
      if (id.empty()) {
        return std::nullopt;
      }

      return id;
    }

    static void remember_pending_preferred_restore(const std::wstring &preferred_id, const std::wstring &steam_device_id) {
      if (preferred_id.empty() || preferred_id == steam_device_id) {
        return;
      }

      std::lock_guard lock {preferred_restore_cache_mutex_ref()};
      pending_preferred_restore_id_ref() = preferred_id;
    }

    static void clear_pending_preferred_restore(const std::wstring &preferred_id = {}) {
      std::lock_guard lock {preferred_restore_cache_mutex_ref()};
      auto &pending_id = pending_preferred_restore_id_ref();
      if (preferred_id.empty() || pending_id == preferred_id) {
        pending_id.clear();
      }
    }

    role_device_ids_t current_default_device_ids() {
      role_device_ids_t device_ids;
      for (int x = 0; x < static_cast<int>(ERole_enum_count); ++x) {
        const auto role = static_cast<ERole>(x);
        auto device = default_device(device_enum, role);
        if (!device) {
          continue;
        }

        audio::wstring_t id;
        if (SUCCEEDED(device->GetId(&id)) && id) {
          device_ids[role_index(role)] = id.get();
        }
      }
      return device_ids;
    }

    /**
     * @brief Windows' preference rank of a render endpoint for a role.
     *
     * Windows stores it as the `Level:<role>` value of the endpoint's MMDevices
     * key; the endpoint id ends with that key's name. See
     * audio_endpoint_preference.h for how the ranks are used.
     */
    static std::optional<std::uint64_t> endpoint_preference_rank(const std::wstring &endpoint_id, ERole role) {
      const auto separator = endpoint_id.rfind(L'.');
      if (separator == std::wstring::npos || separator + 1 >= endpoint_id.size()) {
        return std::nullopt;
      }
      const auto key = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\Render\\" + endpoint_id.substr(separator + 1);
      const auto value = L"Level:" + std::to_wstring(static_cast<int>(role));
      // Windows 11 writes a REG_QWORD; accept a REG_DWORD too.
      std::uint64_t rank = 0;
      DWORD size = sizeof(rank);
      if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), value.c_str(), RRF_RT_REG_QWORD | RRF_RT_REG_DWORD, nullptr, &rank, &size) != ERROR_SUCCESS) {
        return std::nullopt;
      }
      return rank;
    }

    std::wstring endpoint_friendly_name(const std::wstring &endpoint_id) {
      audio::device_t device;
      audio::prop_t prop;
      prop_var_t name;
      if (SUCCEEDED(device_enum->GetDevice(endpoint_id.c_str(), &device)) && device &&
          SUCCEEDED(device->OpenPropertyStore(STGM_READ, &prop)) && prop &&
          SUCCEEDED(prop->GetValue(PKEY_Device_FriendlyName, &name.prop)) && name.prop.vt == VT_LPWSTR && name.prop.pwszVal) {
        return name.prop.pwszVal;
      }
      return endpoint_id;
    }

    /**
     * @brief Per role, the unavailable endpoint the current default only stands in for.
     *
     * A monitor in standby removes its HDMI/DP audio endpoint, and Windows plays
     * through the next endpoint in its preference order until the monitor wakes.
     * If a stream starts then, the captured default is that fallback. The
     * endpoint returned here is re-ranked after the fallback is restored, so
     * Windows switches back to it as it would have without the stream.
     */
    role_device_ids_t unavailable_preferred_device_ids(const role_device_ids_t &defaults, const std::wstring &ignored_id) {
      role_device_ids_t preferred;

      collection_t collection;
      if (FAILED(device_enum->EnumAudioEndpoints(eRender, DEVICE_STATEMASK_ALL, &collection)) || !collection) {
        return preferred;
      }
      UINT count = 0;
      collection->GetCount(&count);

      std::vector<std::pair<std::wstring, DWORD>> endpoints;
      for (UINT x = 0; x < count; ++x) {
        audio::device_t device;
        if (FAILED(collection->Item(x, &device)) || !device) {
          continue;
        }
        audio::wstring_t id;
        DWORD state = 0;
        if (FAILED(device->GetId(&id)) || !id || FAILED(device->GetState(&state))) {
          continue;
        }
        if (ignored_id != id.get()) {
          endpoints.emplace_back(id.get(), state);
        }
      }

      for (int x = 0; x < static_cast<int>(ERole_enum_count); ++x) {
        const auto role = static_cast<ERole>(x);
        const auto &current = defaults[role_index(role)];
        if (current.empty()) {
          continue;
        }
        std::vector<::audio::endpoint_preference::endpoint_t> ranked;
        ranked.reserve(endpoints.size());
        for (const auto &[id, state] : endpoints) {
          ranked.push_back({id, state == DEVICE_STATE_ACTIVE, state == DEVICE_STATE_DISABLED, endpoint_preference_rank(id, role)});
        }
        if (auto id = ::audio::endpoint_preference::unavailable_preferred_endpoint(ranked, current)) {
          BOOST_LOG(info) << "Default audio endpoint for role [" << x << "] is a fallback for unavailable "
                          << utf_utils::to_utf8(endpoint_friendly_name(*id)) << "; it will be preferred again after the stream"sv;
          preferred[role_index(role)] = std::move(*id);
        }
      }
      return preferred;
    }

    static pending_role_restores_t normalize_pending_role_restores(
      pending_role_restores_t roles, const std::wstring &steam, const role_device_ids_t &current
    ) {
      return role_policy_t::normalize(std::move(roles), steam, current);
    }

    static void append_match_field(match_fields_list_t &match_list, match_field_e field, const wchar_t *value) {
      if (value == nullptr || value[0] == L'\0') {
        return;
      }

      const std::wstring candidate {value};
      for (const auto &[existing_field, existing_value] : match_list) {
        if (existing_field == field && existing_value == candidate) {
          return;
        }
      }

      match_list.emplace_back(field, candidate);
    }

    std::optional<match_fields_list_t> preferred_device_match_list(const std::wstring &preferred_id) {
      {
        std::lock_guard lock {preferred_restore_cache_mutex_ref()};
        auto &cache = preferred_restore_cache_ref();
        const auto it = cache.find(preferred_id);
        if (it != cache.end()) {
          return it->second;
        }
      }

      audio::device_t device;
      if (FAILED(device_enum->GetDevice(preferred_id.c_str(), &device)) || !device) {
        return std::nullopt;
      }

      match_fields_list_t match_list;
      match_list.emplace_back(match_field_e::device_id, preferred_id);

      audio::prop_t prop;
      if (FAILED(device->OpenPropertyStore(STGM_READ, &prop)) || !prop) {
        return match_list;
      }

      prop_var_t device_friendly_name;
      prop_var_t adapter_friendly_name;
      prop_var_t device_desc;

      append_match_field(match_list, match_field_e::device_friendly_name,
        SUCCEEDED(prop->GetValue(PKEY_Device_FriendlyName, &device_friendly_name.prop)) ? device_friendly_name.prop.pwszVal : nullptr);
      append_match_field(match_list, match_field_e::device_description,
        SUCCEEDED(prop->GetValue(PKEY_Device_DeviceDesc, &device_desc.prop)) ? device_desc.prop.pwszVal : nullptr);
      append_match_field(match_list, match_field_e::adapter_friendly_name,
        SUCCEEDED(prop->GetValue(PKEY_DeviceInterface_FriendlyName, &adapter_friendly_name.prop)) ? adapter_friendly_name.prop.pwszVal : nullptr);

      {
        std::lock_guard lock {preferred_restore_cache_mutex_ref()};
        preferred_restore_cache_ref()[preferred_id] = match_list;
      }

      return match_list;
    }

    /**
     * @brief Search for currently present audio device_id using multiple match fields.
     * @param match_list Pairs of match fields and values
     * @return Optional pair of matched field and device_id
     */
    std::optional<matched_field_t> find_device_id(const match_fields_list_t &match_list) {
      if (match_list.empty()) {
        return std::nullopt;
      }

      collection_t collection;
      auto status = device_enum->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't enumerate: [0x"sv << util::hex(status).to_string_view() << ']';
        return std::nullopt;
      }

      UINT count = 0;
      collection->GetCount(&count);

      std::vector<std::wstring> matched(match_list.size());
      for (auto x = 0; x < count; ++x) {
        audio::device_t device;
        collection->Item(x, &device);

        audio::wstring_t wstring_id;
        device->GetId(&wstring_id);
        std::wstring device_id = wstring_id.get();

        audio::prop_t prop;
        device->OpenPropertyStore(STGM_READ, &prop);

        prop_var_t adapter_friendly_name;
        prop_var_t device_friendly_name;
        prop_var_t device_desc;

        prop->GetValue(PKEY_Device_FriendlyName, &device_friendly_name.prop);
        prop->GetValue(PKEY_DeviceInterface_FriendlyName, &adapter_friendly_name.prop);
        prop->GetValue(PKEY_Device_DeviceDesc, &device_desc.prop);

        for (size_t i = 0; i < match_list.size(); i++) {
          if (matched[i].empty()) {
            const wchar_t *match_value = nullptr;
            switch (match_list[i].first) {
              case match_field_e::device_id:
                match_value = device_id.c_str();
                break;

              case match_field_e::device_friendly_name:
                match_value = device_friendly_name.prop.pwszVal;
                break;

              case match_field_e::adapter_friendly_name:
                match_value = adapter_friendly_name.prop.pwszVal;
                break;

              case match_field_e::device_description:
                match_value = device_desc.prop.pwszVal;
                break;
            }
            if (match_value && std::wcscmp(match_value, match_list[i].second.c_str()) == 0) {
              matched[i] = device_id;
            }
          }
        }
      }

      for (size_t i = 0; i < match_list.size(); i++) {
        if (!matched[i].empty()) {
          return matched_field_t(match_list[i].first, matched[i]);
        }
      }

      return std::nullopt;
    }

    /**
     * @brief Resets the default audio device from Steam Streaming Speakers.
     * If a preferred device is supplied, tries to restore that exact device,
     * keeping a background retry active if it is temporarily missing (e.g.,
     * HDMI/DP audio coming back after virtual display teardown). While a
     * preferred restore is pending, Steam speakers remain usable instead of
     * falling back to another endpoint.
     * @param preferred_device The endpoint device_id of the device to restore.
     */
    void reset_default_device(const std::string &preferred_device = {}) override {
      // A stream can assign a different endpoint to the console, multimedia,
      // and communications roles. Always keep its recovery role-scoped so the
      // legacy all-role fallback cannot overwrite a role that was restored.
      if (!roles_.assigned().empty()) {
        reset_failed_default_roles();
        return;
      }

      std::wstring preferred_id;
      if (!preferred_device.empty()) {
        preferred_id = utf_utils::from_utf8(preferred_device);
      }
      reset_default_device_impl(true, preferred_id);
    }

    /**
     * @brief Non-blocking variant of reset_default_device() for startup.
     * Tries once to move the default away from Steam speakers without waiting.
     */
    void reset_default_device_no_wait() {
      reset_default_device_impl(false, {});
    }

    /**
     * @brief Restore Steam Streaming Speakers visibility after an interrupted transition.
     *
     * The failed-role fallback hides the endpoint and shows it again. If the
     * process dies in between, the endpoint stays hidden across reboots and
     * every DEVICE_STATE_ACTIVE enumeration misses it, so nothing else can
     * ever heal it. The persisted marker records that Vibepollo owns the hidden
     * state, which keeps this pass from overriding a deliberate user choice.
     */
    void recover_interrupted_visibility_transition() {
      if (!visibility_marker_present()) {
        return;
      }

      const auto marker_id = read_visibility_marker_id();
      std::wstring endpoint_id;
      std::optional<DWORD> endpoint_state;

      collection_t collection;
      const auto enum_status = device_enum->EnumAudioEndpoints(eRender, DEVICE_STATEMASK_ALL, &collection);
      if (FAILED(enum_status)) {
        BOOST_LOG(warning) << "Couldn't enumerate endpoints for audio visibility recovery: [0x"sv << util::hex(enum_status).to_string_view() << ']';
        return;
      }

      UINT count = 0;
      collection->GetCount(&count);
      for (UINT x = 0; x < count; ++x) {
        device_t device;
        if (FAILED(collection->Item(x, &device)) || !device) {
          continue;
        }

        audio::wstring_t wstring_id;
        if (FAILED(device->GetId(&wstring_id)) || !wstring_id) {
          continue;
        }
        std::wstring device_id = wstring_id.get();

        bool matches = marker_id && *marker_id == device_id;
        if (!matches) {
          audio::prop_t prop;
          prop_var_t adapter_friendly_name;
          if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &prop)) && prop &&
              SUCCEEDED(prop->GetValue(PKEY_DeviceInterface_FriendlyName, &adapter_friendly_name.prop)) &&
              adapter_friendly_name.prop.pwszVal) {
            matches = std::wcscmp(adapter_friendly_name.prop.pwszVal, L"Steam Streaming Speakers") == 0;
          }
        }
        if (!matches) {
          continue;
        }

        DWORD state = 0;
        if (FAILED(device->GetState(&state))) {
          continue;
        }

        // Prefer a hidden match: duplicate registrations can leave an active
        // sibling next to the endpoint that actually needs healing.
        endpoint_id = std::move(device_id);
        endpoint_state = state;
        if (state != DEVICE_STATE_ACTIVE) {
          break;
        }
      }

      switch (visibility_recovery::classify_heal(
        true,
        endpoint_state.has_value(),
        endpoint_state && *endpoint_state == DEVICE_STATE_ACTIVE
      )) {
        case visibility_recovery::heal_action_e::none:
          return;
        case visibility_recovery::heal_action_e::retain_marker:
          BOOST_LOG(info) << "Steam audio visibility marker present, but no matching endpoint was found; keeping the marker"sv;
          return;
        case visibility_recovery::heal_action_e::clear_marker:
          clear_visibility_marker();
          return;
        case visibility_recovery::heal_action_e::reshow_endpoint:
          {
            const auto show_status = policy->SetEndpointVisibility(endpoint_id.c_str(), TRUE);
            if (FAILED(show_status)) {
              BOOST_LOG(warning) << "Couldn't restore Steam audio endpoint visibility: [0x"sv << util::hex(show_status).to_string_view() << ']';
              return;
            }
            clear_visibility_marker();
            BOOST_LOG(info) << "Restored Steam audio endpoint visibility after an interrupted transition"sv;
            return;
          }
      }
    }

  private:
    static role_policy_t::registry_t &role_registry() {
      // The worker can consult these caches while exiting. Construct them
      // first so registry/worker destruction precedes cache destruction.
      (void) preferred_restore_cache_mutex_ref();
      (void) preferred_restore_cache_ref();
      (void) pending_preferred_restore_id_ref();
      static role_policy_t::registry_t registry;
      return registry;
    }

    bool is_default_device(const std::wstring &device_id, ERole role = eConsole) {
      auto current_default_dev = default_device(device_enum, role);
      if (!current_default_dev) {
        return false;
      }

      audio::wstring_t current_default_id;
      if (FAILED(current_default_dev->GetId(&current_default_id)) || !current_default_id) {
        return false;
      }

      return device_id == current_default_id.get();
    }

    static std::mutex &pending_restore_mutex_ref() { return role_registry().mutex; }

    static std::jthread &pending_restore_thread_ref() { return role_registry().worker; }

    using pending_restore_token_t = std::shared_ptr<std::atomic_bool>;

    static pending_restore_token_t &pending_restore_token_ref() { return role_registry().token; }

    static pending_role_restores_t &pending_role_restores_ref() { return role_registry().pending; }

    static std::wstring &pending_restore_steam_device_id_ref() { return role_registry().steam; }

    static std::uint64_t &policy_assignment_epoch_ref() { return role_registry().epoch; }

    static role_device_ids_t &policy_assignment_desired_ids_ref() { return role_registry().desired; }

    static void deactivate_pending_restore_worker_locked() {
      auto &token = pending_restore_token_ref();
      if (token) {
        token->store(false, std::memory_order_release);
        token.reset();
      }
      pending_role_restores_ref().clear();
      pending_restore_steam_device_id_ref().clear();
    }

    static bool pending_restore_worker_owns_state_locked(const pending_restore_token_t &token, std::uint64_t epoch) {
      return role_registry().owns_locked(token, epoch);
    }

    static bool pending_restore_worker_can_write(const std::stop_token &stop, const pending_restore_token_t &token, std::uint64_t epoch) {
      return role_registry().owns(stop, token, epoch);
    }

    // The caller holds pending_restore_mutex_ref(). Only roll back the marker
    // when this worker is still the registered owner, so a failed handoff
    // cannot clear a newer worker's pending restore. Clear unconditionally:
    // a failed assignment can leave the old marker intact.
    static std::jthread rollback_pending_restore_worker_locked(const pending_restore_token_t &token) {
      if (pending_restore_token_ref() != token) {
        return {};
      }

      token->store(false, std::memory_order_release);
      clear_pending_preferred_restore();
      pending_role_restores_ref().clear();
      pending_restore_steam_device_id_ref().clear();

      auto failed_thread = std::move(pending_restore_thread_ref());
      pending_restore_token_ref().reset();
      return failed_thread;
    }

    static void retire_pending_restore_task(std::jthread old_thread) {
      if (!old_thread.joinable()) {
        return;
      }

      old_thread.request_stop();
      std::thread([old_thread = std::move(old_thread)]() mutable {
        old_thread.join();
      }).detach();
    }

    static pending_role_restore_handoff_t begin_policy_assignment(role_device_ids_t desired) {
      auto [handoff, worker] = role_registry().begin(std::move(desired));
      retire_pending_restore_task(std::move(worker));
      return handoff;
    }

    static bool policy_assignment_role_is_current(std::uint64_t epoch, ERole role, const std::wstring &id) {
      return role_registry().current(epoch, role, id);
    }

    static bool policy_assignment_is_current(std::uint64_t epoch) {
      return role_registry().current(epoch);
    }

    static bool publish_policy_assignment_role(std::uint64_t epoch, ERole role, const std::wstring &id) {
      return role_registry().publish(epoch, role, id);
    }

    static bool remember_pending_preferred_restore_for_assignment(
      const std::wstring &preferred_id,
      const std::wstring &steam_device_id,
      std::uint64_t assignment_epoch
    ) {
      std::scoped_lock lock(pending_restore_mutex_ref());
      if (policy_assignment_epoch_ref() != assignment_epoch) {
        return false;
      }
      remember_pending_preferred_restore(preferred_id, steam_device_id);
      return true;
    }

    static void clear_pending_preferred_restore_for_assignment(
      std::uint64_t assignment_epoch,
      const std::wstring &preferred_id = {}
    ) {
      std::scoped_lock lock(pending_restore_mutex_ref());
      if (policy_assignment_epoch_ref() == assignment_epoch) {
        clear_pending_preferred_restore(preferred_id);
      }
    }

    void reassert_current_policy_assignment_role(ERole role) {
      // A policy call may return after a newer assignment has already written.
      // Follow the epoch until one repair lands for a still-current target.
      for (int attempt = 0; attempt < 3; ++attempt) {
        std::uint64_t assignment_epoch;
        std::wstring desired_id;
        {
          std::scoped_lock lock(pending_restore_mutex_ref());
          assignment_epoch = policy_assignment_epoch_ref();
          desired_id = policy_assignment_desired_ids_ref()[role_index(role)];
        }
        if (desired_id.empty()) {
          return;
        }

        const auto status = policy->SetDefaultEndpoint(desired_id.c_str(), role);
        if (FAILED(status)) {
          BOOST_LOG(warning) << "Couldn't reassert the current audio endpoint for role ["sv
                             << static_cast<int>(role) << "]: 0x"sv
                             << util::hex(status).to_string_view();
        }
        if (SUCCEEDED(status) &&
            policy_assignment_role_is_current(assignment_epoch, role, desired_id)) {
          return;
        }
      }
    }

    void reassert_current_policy_assignment() {
      for (int x = 0; x < static_cast<int>(ERole_enum_count); ++x) {
        reassert_current_policy_assignment_role(static_cast<ERole>(x));
      }
    }

    std::optional<HRESULT> set_default_endpoint_for_assignment(
      std::uint64_t assignment_epoch,
      ERole role,
      const std::wstring &desired_id
    ) {
      if (!publish_policy_assignment_role(assignment_epoch, role, desired_id)) {
        return std::nullopt;
      }

      const auto status = policy->SetDefaultEndpoint(desired_id.c_str(), role);
      if (!policy_assignment_role_is_current(assignment_epoch, role, desired_id)) {
        reassert_current_policy_assignment_role(role);
        return std::nullopt;
      }
      return status;
    }

    bool publish_policy_assignment_role_for_worker(
      const pending_restore_token_t &token,
      std::uint64_t assignment_epoch,
      ERole role,
      const std::wstring &desired_id
    ) {
      std::scoped_lock lock(pending_restore_mutex_ref());
      if (!pending_restore_worker_owns_state_locked(token, assignment_epoch)) {
        return false;
      }
      policy_assignment_desired_ids_ref()[role_index(role)] = desired_id;
      return true;
    }

    bool adopt_current_policy_endpoint_for_worker(
      const pending_restore_token_t &token,
      std::uint64_t assignment_epoch,
      ERole role
    ) {
      std::wstring current_id;
      auto current_device = default_device(device_enum, role);
      if (current_device) {
        audio::wstring_t device_id;
        if (SUCCEEDED(current_device->GetId(&device_id)) && device_id) {
          current_id = device_id.get();
        }
      }
      return publish_policy_assignment_role_for_worker(
        token,
        assignment_epoch,
        role,
        current_id
      );
    }

    bool adopt_current_policy_endpoint_for_assignment(
      std::uint64_t assignment_epoch,
      ERole role
    ) {
      std::wstring current_id;
      auto current_device = default_device(device_enum, role);
      if (current_device) {
        audio::wstring_t device_id;
        if (SUCCEEDED(current_device->GetId(&device_id)) && device_id) {
          current_id = device_id.get();
        }
      }
      return publish_policy_assignment_role(assignment_epoch, role, current_id);
    }

    std::optional<HRESULT> set_default_endpoint_for_worker(
      const std::stop_token &stop_token,
      const pending_restore_token_t &token,
      std::uint64_t assignment_epoch,
      ERole role,
      const std::wstring &desired_id
    ) {
      if (stop_token.stop_requested() ||
          !publish_policy_assignment_role_for_worker(token, assignment_epoch, role, desired_id)) {
        return std::nullopt;
      }

      const auto status = policy->SetDefaultEndpoint(desired_id.c_str(), role);
      if (!pending_restore_worker_can_write(stop_token, token, assignment_epoch) ||
          !policy_assignment_role_is_current(assignment_epoch, role, desired_id)) {
        reassert_current_policy_assignment_role(role);
        return std::nullopt;
      }
      return status;
    }

    static void start_pending_restore_task(
      const std::wstring &steam_device_id,
      const std::wstring &preferred_id,
      std::uint64_t assignment_epoch
    ) {
      const bool publish_preferred_id = !preferred_id.empty() && preferred_id != steam_device_id;
      auto token = std::make_shared<std::atomic_bool>(true);
      auto start_promise = std::make_shared<std::promise<bool>>();
      auto start_signal = start_promise->get_future().share();
      std::jthread old_thread;
      std::jthread new_thread;
      std::jthread failed_thread;
      try {
        // The thread is gated until the old worker is invalidated and this
        // worker's marker/token are registered below.
        new_thread = std::jthread([steam_device_id, preferred_id, publish_preferred_id, token, start_signal, assignment_epoch](std::stop_token stop_token) {
          if (!start_signal.get() || !pending_restore_worker_can_write(stop_token, token, assignment_epoch)) {
            return;
          }

          co_init_t co_init;
          audio_control_t restore_control;
          if (restore_control.init() != 0) {
            if (publish_preferred_id) {
              audio_control_t::clear_pending_preferred_restore_for_worker(
                preferred_id,
                token,
                assignment_epoch
              );
            }
            return;
          }
          restore_control.run_pending_restore_task(stop_token, steam_device_id, preferred_id, token, assignment_epoch);
        });

        {
          std::scoped_lock lock(pending_restore_mutex_ref());
          if (policy_assignment_epoch_ref() != assignment_epoch) {
            token->store(false, std::memory_order_release);
            start_promise->set_value(false);
          } else {
            deactivate_pending_restore_worker_locked();
            old_thread = std::move(pending_restore_thread_ref());
            old_thread.request_stop();
            pending_restore_thread_ref() = std::move(new_thread);
            pending_restore_token_ref() = token;
            if (publish_preferred_id) {
              remember_pending_preferred_restore(preferred_id, steam_device_id);
            }
            start_promise->set_value(true);
          }
        }

      } catch (...) {
        token->store(false, std::memory_order_release);
        try {
          start_promise->set_value(false);
        } catch (...) {
        }
        {
          std::scoped_lock lock(pending_restore_mutex_ref());
          failed_thread = rollback_pending_restore_worker_locked(token);
        }
        retire_pending_restore_task(std::move(new_thread));
        retire_pending_restore_task(std::move(failed_thread));
        retire_pending_restore_task(std::move(old_thread));
        throw;
      }
      retire_pending_restore_task(std::move(old_thread));
    }

    static void start_pending_role_restore_task(
      const std::wstring &steam_device_id,
      pending_role_restores_t role_restores,
      std::uint64_t assignment_epoch
    ) {
      auto published_role_restores = role_restores;
      std::optional<std::wstring> console_preferred_id;
      for (const auto &role_restore : role_restores) {
        if (role_restore.role == eConsole && !role_restore.preferred_id.empty()) {
          console_preferred_id = role_restore.preferred_id;
          break;
        }
      }

      auto token = std::make_shared<std::atomic_bool>(true);
      auto start_promise = std::make_shared<std::promise<bool>>();
      auto start_signal = start_promise->get_future().share();
      std::jthread old_thread;
      std::jthread new_thread;
      std::jthread failed_thread;
      try {
        // The thread starts immediately, but it cannot initialize COM or
        // touch policy until the protected handoff below signals it.
        new_thread = std::jthread([steam_device_id, role_restores = std::move(role_restores), token, start_signal, assignment_epoch](std::stop_token stop_token) mutable {
          if (!start_signal.get() || !pending_restore_worker_can_write(stop_token, token, assignment_epoch)) {
            return;
          }

          co_init_t co_init;
          audio_control_t restore_control;
          if (restore_control.init() != 0) {
            audio_control_t::clear_pending_role_restores_for_worker(
              role_restores,
              token,
              assignment_epoch
            );
            return;
          }
          restore_control.run_pending_role_restore_task(stop_token, steam_device_id, std::move(role_restores), token, assignment_epoch);
        });

        {
          std::scoped_lock lock(pending_restore_mutex_ref());
          if (policy_assignment_epoch_ref() != assignment_epoch) {
            token->store(false, std::memory_order_release);
            start_promise->set_value(false);
          } else {
            deactivate_pending_restore_worker_locked();
            old_thread = std::move(pending_restore_thread_ref());
            old_thread.request_stop();
            pending_restore_thread_ref() = std::move(new_thread);
            pending_restore_token_ref() = token;
            pending_restore_steam_device_id_ref() = steam_device_id;
            pending_role_restores_ref() = std::move(published_role_restores);
            if (console_preferred_id) {
              remember_pending_preferred_restore(*console_preferred_id, steam_device_id);
            } else {
              clear_pending_preferred_restore();
            }
            start_promise->set_value(true);
          }
        }

      } catch (...) {
        token->store(false, std::memory_order_release);
        try {
          start_promise->set_value(false);
        } catch (...) {
        }
        {
          std::scoped_lock lock(pending_restore_mutex_ref());
          failed_thread = rollback_pending_restore_worker_locked(token);
        }
        retire_pending_restore_task(std::move(new_thread));
        retire_pending_restore_task(std::move(failed_thread));
        retire_pending_restore_task(std::move(old_thread));
        throw;
      }
      retire_pending_restore_task(std::move(old_thread));
    }

    void run_pending_restore_task(
      std::stop_token stop_token,
      const std::wstring &steam_device_id,
      const std::wstring &preferred_id,
      const pending_restore_token_t &token,
      std::uint64_t assignment_epoch
    ) {
      bool try_preferred_restore = !preferred_id.empty() && preferred_id != steam_device_id;
      bool retry_fallback_reset = true;

      device_arrival_notification_t arrival_notifier(steam_device_id);
      HANDLE cancel_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      if (!cancel_event) {
        BOOST_LOG(warning) << "Failed to create background restore cancellation event"sv;
      }
      auto cancel_event_guard = util::fail_guard([&]() {
        if (cancel_event) {
          CloseHandle(cancel_event);
        }
      });
      std::optional<std::stop_callback<std::function<void()>>> stop_callback;
      if (cancel_event) {
        stop_callback.emplace(stop_token, [cancel_event]() {
          SetEvent(cancel_event);
        });
      }

      auto reg_status = device_enum->RegisterEndpointNotificationCallback(&arrival_notifier);
      const bool have_notifications = SUCCEEDED(reg_status);
      if (!have_notifications) {
        BOOST_LOG(warning) << "Failed to register device arrival notification for background restore: "sv
                           << util::hex(reg_status).to_string_view();
      }
      auto unreg_guard = util::fail_guard([&]() {
        if (have_notifications) {
          device_enum->UnregisterEndpointNotificationCallback(&arrival_notifier);
        }
      });

      if (try_preferred_restore) {
        BOOST_LOG(info) << "Waiting in background to restore the original default audio device"sv;
      } else {
        BOOST_LOG(info) << "Waiting in background for a non-Steam audio device to appear"sv;
      }

      while (pending_restore_worker_can_write(stop_token, token, assignment_epoch)) {
        if (try_preferred_restore) {
          auto preferred_result = try_restore_preferred(
            preferred_id,
            steam_device_id,
            assignment_epoch,
            &stop_token,
            token
          );
          if (preferred_result == reset_result_e::success) {
            return;
          }
          if (preferred_result == reset_result_e::fatal) {
            clear_pending_preferred_restore_for_worker(
              preferred_id,
              token,
              assignment_epoch
            );
            return;
          }
          if (preferred_result == reset_result_e::inactive) {
            return;
          }

          arrival_notifier.wait(cancel_event, 1000);
          continue;
        }

        if (retry_fallback_reset && is_default_device(steam_device_id)) {
          auto fallback_result = try_reset_from_steam(
            steam_device_id,
            assignment_epoch,
            &stop_token,
            token
          );
          if (fallback_result == reset_result_e::fatal) {
            return;
          }
          if (fallback_result == reset_result_e::inactive) {
            return;
          }
          if (fallback_result == reset_result_e::success && !try_preferred_restore) {
            return;
          }
          if (fallback_result == reset_result_e::no_device) {
            retry_fallback_reset = false;
          }
        } else if (retry_fallback_reset && !try_preferred_restore) {
          return;
        }

        // If notification registration failed, use the timed wait as a polling
        // backoff so a fallback endpoint that appears later is still retried.
        if (arrival_notifier.wait(cancel_event, 1000) || !have_notifications) {
          retry_fallback_reset = true;
        }
      }
    }

    void reset_failed_default_roles() {
      const auto steam = find_device_id(match_steam_speakers());
      roles_.reset_failed(steam ? steam->second : std::wstring {});
    }

    void reset_default_device_impl(bool wait_for_device, const std::wstring &preferred_id) {
      auto assignment_handoff = begin_policy_assignment(current_default_device_ids());
      const auto assignment_epoch = assignment_handoff.assignment_epoch;

      auto matched_steam = find_device_id(match_steam_speakers());
      if (!matched_steam) {
        return;
      }
      auto steam_device_id = matched_steam->second;

      // If the user already switched away from Steam speakers, leave the newer
      // default alone instead of restoring the previously recorded endpoint.
      if (!is_default_device(steam_device_id)) {
        clear_pending_preferred_restore_for_assignment(assignment_epoch);
        return;
      }

      // Avoid restoring back to Steam speakers if that's somehow what got
      // recorded as the original host sink.
      std::wstring effective_preferred_id = preferred_id;
      if (effective_preferred_id.empty() || effective_preferred_id == steam_device_id) {
        auto pending_preferred_id = pending_preferred_restore_id();
        if (pending_preferred_id) {
          effective_preferred_id = *pending_preferred_id;
        }
      }
      bool try_preferred_restore = !effective_preferred_id.empty() && effective_preferred_id != steam_device_id;

      if (try_preferred_restore) {
        if (!remember_pending_preferred_restore_for_assignment(
              effective_preferred_id,
              steam_device_id,
              assignment_epoch)) {
          return;
        }

        auto result = try_restore_preferred(
          effective_preferred_id,
          steam_device_id,
          assignment_epoch
        );
        if (result == reset_result_e::success) {
          return;
        }
        if (result == reset_result_e::fatal) {
          clear_pending_preferred_restore_for_assignment(
            assignment_epoch,
            effective_preferred_id
          );
        } else if (result == reset_result_e::inactive) {
          return;
        } else if (wait_for_device) {
          start_pending_restore_task(
            steam_device_id,
            effective_preferred_id,
            assignment_epoch
          );
          return;
        } else {
          return;
        }
      }

      // SetEndpointVisibility() is an unbounded RPC into the Windows audio
      // service. Keep it off the session audio thread so a stalled policy call
      // cannot prevent session teardown from completing.
      if (wait_for_device) {
        start_pending_restore_task(steam_device_id, {}, assignment_epoch);
        return;
      }

      (void) try_reset_from_steam(steam_device_id, assignment_epoch);
    }

    enum class reset_result_e {
      success,       ///< A non-Steam device was set as default
      no_device,     ///< No non-Steam device is available yet (retriable)
      inactive,      ///< A superseded background worker must not write
      fatal,         ///< Unrecoverable failure (do not retry)
    };

    /**
     * @brief Retires the pending preferred-restore marker for whichever owner
     * is running, so the background worker and the session-thread assignment
     * release it under exactly the same ownership rules.
     */
    static void clear_pending_preferred_restore_for_caller(
      const std::wstring &preferred_id,
      std::uint64_t assignment_epoch,
      const std::stop_token *stop_token,
      const pending_restore_token_t &token
    ) {
      if (stop_token) {
        clear_pending_preferred_restore_for_worker(
          preferred_id,
          token,
          assignment_epoch
        );
      } else {
        clear_pending_preferred_restore_for_assignment(
          assignment_epoch,
          preferred_id
        );
      }
    }

    /**
     * @brief Attempts to set a specific device as the default for the roles
     * Steam Streaming Speakers still owns.
     * Used to restore the user's original default device after a streaming
     * session ends. Verifies the device is currently active before touching the
     * policy so we don't bind to a missing endpoint. Only the roles that are
     * still assigned to Steam speakers are rewritten. A role the user points at
     * another endpoint (commonly a separate default communications headset) is
     * adopted as-is and must never be overwritten with the preferred endpoint.
     * @param preferred_id Endpoint device_id of the device to restore.
     * @param steam_device_id The device ID of Steam Streaming Speakers.
     * @return success if every Steam-owned role was restored or released,
     *         no_device if the device isn't active right now, fatal if the
     *         policy call rejected it.
     */
    reset_result_e try_restore_preferred(
      const std::wstring &preferred_id,
      const std::wstring &steam_device_id,
      std::uint64_t assignment_epoch,
      const std::stop_token *stop_token = nullptr,
      const pending_restore_token_t &token = {}
    ) {
      // Record which roles are actually on Steam before resolving anything.
      // Every other role belongs to the user and stays untouched by this
      // restore, exactly like the role-aware fallback reset.
      std::vector<ERole> steam_roles;
      for (int x = 0; x < (int) ERole_enum_count; ++x) {
        const auto role = static_cast<ERole>(x);
        if (is_default_device(steam_device_id, role)) {
          steam_roles.push_back(role);
        }
      }
      if (steam_roles.empty()) {
        // Steam speakers no longer hold any role, so this restore is already
        // satisfied. Retire the marker instead of waiting for the preferred
        // endpoint just to overwrite the newer defaults with it.
        clear_pending_preferred_restore_for_caller(
          preferred_id,
          assignment_epoch,
          stop_token,
          token
        );
        return reset_result_e::success;
      }

      auto match_list = preferred_device_match_list(preferred_id);
      if (!match_list) {
        return reset_result_e::no_device;
      }

      auto matched = find_device_id(*match_list);
      if (!matched) {
        return reset_result_e::no_device;
      }

      const auto &resolved_id = matched->second;

      int failure = 0;
      int restored = 0;
      for (const auto role : steam_roles) {
        // Re-check ownership immediately before writing. The user may have
        // moved this role while the preferred endpoint was re-enumerated, so
        // adopt that newer default instead of replacing it.
        if (!is_default_device(steam_device_id, role)) {
          const bool adopted =
            stop_token ?
              adopt_current_policy_endpoint_for_worker(token, assignment_epoch, role) :
              adopt_current_policy_endpoint_for_assignment(assignment_epoch, role);
          if (!adopted) {
            return reset_result_e::inactive;
          }
          continue;
        }

        std::optional<HRESULT> result;
        if (stop_token) {
          result = set_default_endpoint_for_worker(
            *stop_token,
            token,
            assignment_epoch,
            role,
            resolved_id
          );
        } else {
          result = set_default_endpoint_for_assignment(
            assignment_epoch,
            role,
            resolved_id
          );
        }
        if (!result) {
          return reset_result_e::inactive;
        }
        const auto hr = *result;
        if (FAILED(hr)) {
          BOOST_LOG(warning) << "Couldn't restore preferred audio endpoint for role ["sv << static_cast<int>(role)
                             << "]: 0x"sv << util::hex(hr).to_string_view();
          ++failure;
          continue;
        }
        ++restored;
      }

      if (failure) {
        return reset_result_e::fatal;
      }

      if (restored) {
        if (resolved_id != preferred_id) {
          BOOST_LOG(info) << "Restored original default audio device via re-enumerated endpoint"sv;
        } else {
          BOOST_LOG(info) << "Restored original default audio device"sv;
        }
      }
      clear_pending_preferred_restore_for_caller(
        preferred_id,
        assignment_epoch,
        stop_token,
        token
      );
      return reset_result_e::success;
    }

    /**
     * @brief Show the Steam endpoint again, retrying briefly on failure.
     *
     * Re-showing is mandatory cleanup: a hidden endpoint outlives the process
     * and every reboot. The retries are bounded and deliberately ignore
     * cancellation; the persisted marker covers any failure that remains.
     */
    HRESULT show_steam_endpoint_with_retry(const std::wstring &steam_device_id) {
      auto show_status = policy->SetEndpointVisibility(steam_device_id.c_str(), TRUE);
      for (int attempt = 0; FAILED(show_status) && attempt < 2; ++attempt) {
        std::this_thread::sleep_for(250ms);
        show_status = policy->SetEndpointVisibility(steam_device_id.c_str(), TRUE);
      }
      if (SUCCEEDED(show_status)) {
        clear_visibility_marker();
      }
      return show_status;
    }

    /**
     * @brief Attempts to move the default audio device away from Steam Streaming Speakers.
     * Temporarily disables Steam speakers so the OS picks another default,
     * then re-enables them and confirms the new default. Only the roles that are
     * still assigned to Steam speakers are rewritten, and each of those roles is
     * moved to the fallback Windows picked for that role. A role the user points
     * at another endpoint (commonly a separate default communications headset)
     * must never be overwritten with the playback fallback.
     * @param steam_device_id The device ID of Steam Streaming Speakers.
     * @return Result indicating success, retriable failure, or fatal failure.
     */
    reset_result_e try_reset_from_steam(
      const std::wstring &steam_device_id,
      std::uint64_t assignment_epoch,
      const std::stop_token *stop_token = nullptr,
      const pending_restore_token_t &token = {}
    ) {
      if ((stop_token &&
           !pending_restore_worker_can_write(*stop_token, token, assignment_epoch)) ||
          (!stop_token && !policy_assignment_is_current(assignment_epoch))) {
        return reset_result_e::inactive;
      }

      // Record which roles are actually on Steam before hiding it. Every other
      // role belongs to the user and stays untouched by this recovery.
      std::vector<ERole> steam_roles;
      for (int x = 0; x < (int) ERole_enum_count; ++x) {
        const auto role = static_cast<ERole>(x);
        if (is_default_device(steam_device_id, role)) {
          steam_roles.push_back(role);
        }
      }
      if (steam_roles.empty()) {
        return reset_result_e::success;
      }

      // Dying between the hide and the show leaves the endpoint hidden across
      // reboots. During shutdown that race is likely; leave the defaults alone.
      if (process_shutdown_in_progress()) {
        BOOST_LOG(info) << "Skipping the Steam audio visibility fallback during shutdown"sv;
        return reset_result_e::fatal;
      }

      // Record the transition first so an interrupted hide/show is healed at
      // the next startup instead of leaving the endpoint hidden forever.
      if (!write_visibility_marker(steam_device_id)) {
        BOOST_LOG(warning) << "Couldn't record the Steam audio visibility transition; skipping the visibility fallback"sv;
        return reset_result_e::fatal;
      }

      // Always issue the matching enable call, even when the hide call reports
      // failure or the assignment is superseded while Windows is servicing it.
      role_device_ids_t fallback_device_ids;
      const auto hide_status =
        policy->SetEndpointVisibility(steam_device_id.c_str(), FALSE);
      if (SUCCEEDED(hide_status)) {
        for (const auto role : steam_roles) {
          auto new_default_dev = default_device(device_enum, role);
          if (!new_default_dev) {
            continue;
          }

          audio::wstring_t new_default_id;
          if (SUCCEEDED(new_default_dev->GetId(&new_default_id)) && new_default_id) {
            fallback_device_ids[role_index(role)] = new_default_id.get();
          }
        }
      }
      const auto show_status = show_steam_endpoint_with_retry(steam_device_id);

      const bool assignment_active =
        stop_token ?
          pending_restore_worker_can_write(*stop_token, token, assignment_epoch) :
          policy_assignment_is_current(assignment_epoch);
      if (!assignment_active) {
        reassert_current_policy_assignment();
        return reset_result_e::inactive;
      }
      if (FAILED(hide_status)) {
        BOOST_LOG(warning) << "Failed to disable Steam audio device: "sv
                           << util::hex(hide_status).to_string_view();
        if (FAILED(show_status)) {
          BOOST_LOG(warning) << "Failed to enable Steam audio device after the hide failure: "sv
                             << util::hex(show_status).to_string_view();
        }
        return reset_result_e::fatal;
      }
      if (FAILED(show_status)) {
        BOOST_LOG(warning) << "Failed to enable Steam audio device: "sv
                           << util::hex(show_status).to_string_view();
        return reset_result_e::fatal;
      }

      bool no_device = false;
      int failure = 0;
      for (const auto role : steam_roles) {
        // Windows may have kept the endpoint it selected while Steam was
        // hidden, or the user may have picked another device. Adopt that newer
        // default for this role instead of replacing it with the fallback.
        if (!is_default_device(steam_device_id, role)) {
          const bool adopted =
            stop_token ?
              adopt_current_policy_endpoint_for_worker(token, assignment_epoch, role) :
              adopt_current_policy_endpoint_for_assignment(assignment_epoch, role);
          if (!adopted) {
            return reset_result_e::inactive;
          }
          continue;
        }

        const auto &new_default_id = fallback_device_ids[role_index(role)];
        if (new_default_id.empty()) {
          no_device = true;
          continue;
        }

        std::optional<HRESULT> result;
        if (stop_token) {
          result = set_default_endpoint_for_worker(
            *stop_token,
            token,
            assignment_epoch,
            role,
            new_default_id
          );
        } else {
          result = set_default_endpoint_for_assignment(
            assignment_epoch,
            role,
            new_default_id
          );
        }
        if (!result) {
          return reset_result_e::inactive;
        }
        const auto status = *result;
        if (FAILED(status)) {
          BOOST_LOG(warning) << "Couldn't set new default audio endpoint for role ["sv << static_cast<int>(role) << "]: 0x"sv << util::hex(status).to_string_view();
          ++failure;
        }
      }

      if (failure) {
        return reset_result_e::fatal;
      }
      if (no_device) {
        return reset_result_e::no_device;
      }

      BOOST_LOG(info) << "Successfully reset default audio device"sv;
      return reset_result_e::success;
    }

    using role_restore_result_e = role_policy_t::retry_result_e;

    static void clear_pending_preferred_restore_for_worker(
      const std::wstring &preferred_id,
      const pending_restore_token_t &token,
      std::uint64_t assignment_epoch
    ) {
      if (preferred_id.empty()) {
        return;
      }

      std::scoped_lock lock(pending_restore_mutex_ref());
      if (pending_restore_worker_owns_state_locked(token, assignment_epoch)) {
        clear_pending_preferred_restore(preferred_id);
      }
    }

    static bool update_pending_role_restore_for_worker(
      const pending_role_restore_t &role_restore,
      const pending_restore_token_t &token,
      std::uint64_t assignment_epoch,
      bool publish_expected_endpoint = true
    ) {
      std::scoped_lock lock(pending_restore_mutex_ref());
      if (!pending_restore_worker_owns_state_locked(token, assignment_epoch)) {
        return false;
      }

      for (auto &published_restore : pending_role_restores_ref()) {
        if (published_restore.role == role_restore.role) {
          published_restore = role_restore;
          if (publish_expected_endpoint) {
            policy_assignment_desired_ids_ref()[role_index(role_restore.role)] =
              role_restore.expected_current_id;
          }
          return true;
        }
      }

      return false;
    }

    static void clear_pending_role_restore_for_worker(
      const pending_role_restore_t &role_restore,
      const pending_restore_token_t &token,
      std::uint64_t assignment_epoch
    ) {
      std::scoped_lock lock(pending_restore_mutex_ref());
      if (!pending_restore_worker_owns_state_locked(token, assignment_epoch)) {
        return;
      }

      auto &published_restores = pending_role_restores_ref();
      for (auto it = published_restores.begin(); it != published_restores.end(); ++it) {
        if (it->role == role_restore.role) {
          published_restores.erase(it);
          break;
        }
      }
      if (published_restores.empty()) {
        pending_restore_steam_device_id_ref().clear();
      }

      if (role_restore.role == eConsole && !role_restore.preferred_id.empty()) {
        clear_pending_preferred_restore(role_restore.preferred_id);
      }
    }

    static void clear_pending_role_restores_for_worker(
      const pending_role_restores_t &role_restores,
      const pending_restore_token_t &token,
      std::uint64_t assignment_epoch
    ) {
      std::scoped_lock lock(pending_restore_mutex_ref());
      if (!pending_restore_worker_owns_state_locked(token, assignment_epoch)) {
        return;
      }

      pending_role_restores_ref().clear();
      pending_restore_steam_device_id_ref().clear();
      for (const auto &role_restore : role_restores) {
        if (role_restore.role == eConsole && !role_restore.preferred_id.empty()) {
          clear_pending_preferred_restore(role_restore.preferred_id);
        }
      }
    }

    role_restore_result_e try_restore_pending_role(
      const pending_role_restore_t &role, const std::stop_token &stop,
      const pending_restore_token_t &token, std::uint64_t epoch
    ) {
      const auto result = roles_.retry(role, stop, token, epoch);
      if (result == role_restore_result_e::restored)
        BOOST_LOG(info) << "Restored captured audio endpoint for role [" << static_cast<int>(role.role) << ']';
      return result;
    }

    reset_result_e try_reset_pending_roles_from_steam(
      const std::wstring &steam_device_id,
      pending_role_restores_t &role_restores,
      const std::stop_token &stop_token,
      const pending_restore_token_t &token,
      std::uint64_t assignment_epoch
    ) {
      if (!pending_restore_worker_can_write(stop_token, token, assignment_epoch)) {
        return reset_result_e::inactive;
      }

      std::vector<std::size_t> steam_role_indexes;
      for (std::size_t i = 0; i < role_restores.size(); ++i) {
        const auto &role_restore = role_restores[i];
        if (role_restore.expected_current_id == steam_device_id && is_default_device(steam_device_id, role_restore.role)) {
          steam_role_indexes.push_back(i);
        }
      }
      if (steam_role_indexes.empty()) {
        return reset_result_e::success;
      }

      if (!pending_restore_worker_can_write(stop_token, token, assignment_epoch)) {
        return reset_result_e::inactive;
      }

      // Dying between the hide and the show leaves the endpoint hidden across
      // reboots. During shutdown that race is likely; leave the defaults alone.
      if (process_shutdown_in_progress()) {
        BOOST_LOG(info) << "Skipping the Steam audio visibility fallback during shutdown"sv;
        return reset_result_e::fatal;
      }

      // Record the transition first so an interrupted hide/show is healed at
      // the next startup instead of leaving the endpoint hidden forever.
      if (!write_visibility_marker(steam_device_id)) {
        BOOST_LOG(warning) << "Couldn't record the Steam audio visibility transition; skipping the visibility fallback"sv;
        return reset_result_e::fatal;
      }

      // Publish ownership of the whole visibility transition before Windows
      // moves any role away from Steam. A new stream can then normalize the
      // transferred record against the live fallback without waiting here.
      for (const auto index : steam_role_indexes) {
        auto &role_restore = role_restores[index];
        role_restore.fallback_transition = true;
        if (!update_pending_role_restore_for_worker(
              role_restore,
              token,
              assignment_epoch,
              false)) {
          return reset_result_e::inactive;
        }
      }

      std::vector<std::wstring> fallback_device_ids(role_restores.size());
      const auto hide_status =
        policy->SetEndpointVisibility(steam_device_id.c_str(), FALSE);
      if (SUCCEEDED(hide_status)) {
        for (const auto index : steam_role_indexes) {
          auto &role_restore = role_restores[index];
          auto new_default_dev = default_device(device_enum, role_restore.role);
          if (!new_default_dev) {
            continue;
          }

          audio::wstring_t new_default_id;
          if (SUCCEEDED(new_default_dev->GetId(&new_default_id)) && new_default_id) {
            fallback_device_ids[index] = new_default_id.get();
          }
        }
      }

      // Always re-enable Steam after hiding it, even if cancellation races
      // with the fallback or the hide call reports failure.
      const auto show_status = show_steam_endpoint_with_retry(steam_device_id);
      if (!pending_restore_worker_can_write(stop_token, token, assignment_epoch)) {
        reassert_current_policy_assignment();
        return reset_result_e::inactive;
      }
      if (FAILED(hide_status)) {
        BOOST_LOG(warning) << "Failed to disable Steam audio device: "sv
                           << util::hex(hide_status).to_string_view();
        if (FAILED(show_status)) {
          BOOST_LOG(warning) << "Failed to enable Steam audio device after the hide failure: "sv
                             << util::hex(show_status).to_string_view();
        }
        return reset_result_e::fatal;
      }
      if (FAILED(show_status)) {
        BOOST_LOG(warning) << "Failed to enable Steam audio device: "sv
                           << util::hex(show_status).to_string_view();
        // Windows already chose a fallback while Steam was hidden. Publish
        // that exact role ownership below even when showing Steam fails, so
        // the captured endpoint can still be restored when it returns.
      }

      bool no_device = false;
      int failure = 0;
      for (const auto index : steam_role_indexes) {
        if (!pending_restore_worker_can_write(stop_token, token, assignment_epoch)) {
          return reset_result_e::inactive;
        }

        auto &role_restore = role_restores[index];
        const auto &fallback_device_id = fallback_device_ids[index];

        if (!is_default_device(steam_device_id, role_restore.role)) {
          // Windows may have kept the endpoint it selected while Steam was
          // hidden. Treat that as product-owned only when it is the exact
          // candidate we observed; otherwise leave the newer default alone.
          if (!fallback_device_id.empty() && is_default_device(fallback_device_id, role_restore.role)) {
            role_restore.expected_current_id = fallback_device_id;
            role_restore.fallback_transition = false;
            if (!update_pending_role_restore_for_worker(
                  role_restore,
                  token,
                  assignment_epoch)) {
              reassert_current_policy_assignment_role(role_restore.role);
              return reset_result_e::inactive;
            }
          } else {
            if (!adopt_current_policy_endpoint_for_worker(
                  token,
                  assignment_epoch,
                  role_restore.role)) {
              return reset_result_e::inactive;
            }
            role_restore.expected_current_id.clear();
            role_restore.fallback_transition = false;
            clear_pending_role_restore_for_worker(
              role_restore,
              token,
              assignment_epoch
            );
          }
          continue;
        }

        if (fallback_device_id.empty()) {
          role_restore.fallback_transition = false;
          if (!update_pending_role_restore_for_worker(
                role_restore,
                token,
                assignment_epoch)) {
            reassert_current_policy_assignment_role(role_restore.role);
            return reset_result_e::inactive;
          }
          no_device = true;
          continue;
        }

        // Check the role again immediately before writing so a user change
        // cannot be replaced by the fallback chosen for another role.
        if (!is_default_device(steam_device_id, role_restore.role)) {
          if (!adopt_current_policy_endpoint_for_worker(
                token,
                assignment_epoch,
                role_restore.role)) {
            return reset_result_e::inactive;
          }
          role_restore.expected_current_id.clear();
          role_restore.fallback_transition = false;
          clear_pending_role_restore_for_worker(
            role_restore,
            token,
            assignment_epoch
          );
          continue;
        }
        auto result = set_default_endpoint_for_worker(
          stop_token,
          token,
          assignment_epoch,
          role_restore.role,
          fallback_device_id
        );
        if (!result) {
          return reset_result_e::inactive;
        }
        const auto status = *result;
        if (FAILED(status)) {
          BOOST_LOG(warning) << "Couldn't set new default audio endpoint for role ["sv
                             << static_cast<int>(role_restore.role) << "]: 0x"sv
                             << util::hex(status).to_string_view();
          role_restore.fallback_transition = false;
          if (!update_pending_role_restore_for_worker(
                role_restore,
                token,
                assignment_epoch)) {
            reassert_current_policy_assignment_role(role_restore.role);
            return reset_result_e::inactive;
          }
          ++failure;
          continue;
        }

        role_restore.expected_current_id = fallback_device_id;
        role_restore.fallback_transition = false;
        if (!update_pending_role_restore_for_worker(
              role_restore,
              token,
              assignment_epoch)) {
          reassert_current_policy_assignment_role(role_restore.role);
          return reset_result_e::inactive;
        }
      }

      if (FAILED(show_status)) {
        return reset_result_e::fatal;
      }
      if (failure) {
        BOOST_LOG(warning) << "Keeping "sv << failure
                           << " failed role-specific audio fallback reset(s) queued for retry"sv;
        return reset_result_e::success;
      }
      return no_device ? reset_result_e::no_device : reset_result_e::success;
    }

    void run_pending_role_restore_task(
      std::stop_token stop_token,
      const std::wstring &steam_device_id,
      pending_role_restores_t role_restores,
      const pending_restore_token_t &token,
      std::uint64_t assignment_epoch
    ) {
      device_arrival_notification_t arrival_notifier(steam_device_id);
      HANDLE cancel_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      if (!cancel_event) {
        BOOST_LOG(warning) << "Failed to create background restore cancellation event"sv;
      }
      auto cancel_event_guard = util::fail_guard([&]() {
        if (cancel_event) {
          CloseHandle(cancel_event);
        }
      });
      std::optional<std::stop_callback<std::function<void()>>> stop_callback;
      if (cancel_event) {
        stop_callback.emplace(stop_token, [cancel_event]() {
          SetEvent(cancel_event);
        });
      }

      auto reg_status = device_enum->RegisterEndpointNotificationCallback(&arrival_notifier);
      const bool have_notifications = SUCCEEDED(reg_status);
      if (!have_notifications) {
        BOOST_LOG(warning) << "Failed to register device arrival notification for background restore: "sv
                           << util::hex(reg_status).to_string_view();
      }
      auto unreg_guard = util::fail_guard([&]() {
        if (have_notifications) {
          device_enum->UnregisterEndpointNotificationCallback(&arrival_notifier);
        }
      });

      BOOST_LOG(info) << "Waiting in background to restore failed audio roles"sv;
      bool retry_fallback_reset = true;
      bool visibility_fallback_available = true;
      while (pending_restore_worker_can_write(stop_token, token, assignment_epoch) &&
             !role_restores.empty()) {
        bool needs_fallback = false;
        for (auto it = role_restores.begin(); it != role_restores.end();) {
          const auto result = try_restore_pending_role(
            *it,
            stop_token,
            token,
            assignment_epoch
          );
          if (result == role_restore_result_e::restored || result == role_restore_result_e::no_longer_owned) {
            clear_pending_role_restore_for_worker(
              *it,
              token,
              assignment_epoch
            );
            it = role_restores.erase(it);
            continue;
          }
          if (result == role_restore_result_e::inactive) {
            return;
          }
          if (result == role_restore_result_e::failed) {
            // A direct restore can fail even after the endpoint is visible.
            // While the role is still product-owned Steam, fall back from it
            // instead of leaving that role stuck there.
            if (it->expected_current_id != steam_device_id) {
              // Keep retrying a captured endpoint while the exact fallback we
              // selected remains active. Only a newer live choice releases it.
              if (is_default_device(it->expected_current_id, it->role)) {
                ++it;
                continue;
              }
              if (!adopt_current_policy_endpoint_for_worker(
                    token,
                    assignment_epoch,
                    it->role)) {
                return;
              }
              clear_pending_role_restore_for_worker(
                *it,
                token,
                assignment_epoch
              );
              it = role_restores.erase(it);
              continue;
            }
            needs_fallback = true;
            ++it;
            continue;
          }

          needs_fallback = needs_fallback || it->expected_current_id == steam_device_id;
          ++it;
        }

        if (needs_fallback && retry_fallback_reset && visibility_fallback_available) {
          const auto fallback_result = try_reset_pending_roles_from_steam(
            steam_device_id,
            role_restores,
            stop_token,
            token,
            assignment_epoch
          );
          if (fallback_result == reset_result_e::fatal) {
            if (process_shutdown_in_progress()) {
              clear_pending_role_restores_for_worker(
                role_restores,
                token,
                assignment_epoch
              );
              return;
            }

            // A failed visibility RPC or marker write does not release the
            // captured endpoints. Stop using that fallback, but keep direct
            // restoration queued while the exact owned default is selected.
            visibility_fallback_available = false;
            for (auto it = role_restores.begin(); it != role_restores.end();) {
              // The fallback may have retired a role after a newer choice
              // during the RPC. Its published record is already gone; remove
              // the local record before republishing the surviving roles.
              if (it->expected_current_id.empty()) {
                it = role_restores.erase(it);
                continue;
              }
              it->fallback_transition = false;
              if (!update_pending_role_restore_for_worker(*it, token, assignment_epoch)) {
                return;
              }
              ++it;
            }
          }
          if (fallback_result == reset_result_e::inactive) {
            return;
          }
          if (fallback_result == reset_result_e::no_device) {
            // Do not keep hiding and re-enabling Steam every second when no
            // replacement endpoint exists. A device-arrival notification
            // below re-enables this targeted fallback attempt.
            retry_fallback_reset = false;
          }
        }

        // Roles without a captured endpoint need only the immediate fallback.
        // Any role with a captured endpoint stays queued until that endpoint
        // returns, but only while its expected fallback remains selected.
        for (auto it = role_restores.begin(); it != role_restores.end();) {
          if (it->expected_current_id.empty() ||
              (it->preferred_id.empty() &&
               (it->expected_current_id != steam_device_id || !visibility_fallback_available))) {
            clear_pending_role_restore_for_worker(
              *it,
              token,
              assignment_epoch
            );
            it = role_restores.erase(it);
          } else {
            ++it;
          }
        }
        if (role_restores.empty()) {
          return;
        }

        // If notification registration failed, use the timed wait as a polling
        // backoff so a fallback endpoint that appears later is still retried.
        if (arrival_notifier.wait(cancel_event, 1000) || !have_notifications) {
          retry_fallback_reset = true;
        }
      }
    }

  public:

    /**
     * @brief Installs the Steam Streaming Speakers driver, if present.
     * @return `true` if installation was successful.
     */
    bool install_steam_audio_drivers() {
#ifdef STEAM_DRIVER_SUBDIR
      // MinGW's libnewdev.a is missing DiInstallDriverW() even though the headers have it,
      // so we have to load it at runtime. It's Vista or later, so it will always be available.
      auto newdev = LoadLibraryExW(L"newdev.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!newdev) {
        BOOST_LOG(error) << "newdev.dll failed to load"sv;
        return false;
      }
      auto fg = util::fail_guard([newdev]() {
        FreeLibrary(newdev);
      });

      auto fn_DiInstallDriverW = (decltype(DiInstallDriverW) *) GetProcAddress(newdev, "DiInstallDriverW");
      if (!fn_DiInstallDriverW) {
        BOOST_LOG(error) << "DiInstallDriverW() is missing"sv;
        return false;
      }

      // Capture each role separately because installing the driver may replace
      // only some of the current policy endpoints.
      const auto old_default_ids = current_default_device_ids();

      // Install the Steam Streaming Speakers driver
      WCHAR driver_path[MAX_PATH] = {};
      ExpandEnvironmentStringsW(STEAM_AUDIO_DRIVER_PATH, driver_path, ARRAYSIZE(driver_path));
      if (fn_DiInstallDriverW(nullptr, driver_path, 0, nullptr)) {
        BOOST_LOG(info) << "Successfully installed Steam Streaming Speakers"sv;

        // Wait for 5 seconds to allow the audio subsystem to reconfigure things before
        // modifying the default audio device or enumerating devices again.
        Sleep(5000);

        // Restore only roles that Windows moved to the newly installed endpoint.
        // Recheck immediately before each write so a concurrent user choice wins.
        if (auto matched_steam = find_device_id(match_steam_speakers())) {
          for (int x = 0; x < static_cast<int>(ERole_enum_count); ++x) {
            const auto role = static_cast<ERole>(x);
            const auto &old_default_id = old_default_ids[role_index(role)];
            if (old_default_id.empty() || !is_default_device(matched_steam->second, role)) {
              continue;
            }

            const auto status = policy->SetDefaultEndpoint(old_default_id.c_str(), role);
            if (FAILED(status)) {
              BOOST_LOG(warning) << "Couldn't restore pre-install audio endpoint for role ["sv
                                 << x << "]: 0x"sv
                                 << util::hex(status).to_string_view();
            }
          }
        }

        return true;
      } else {
        auto err = GetLastError();
        switch (err) {
          case ERROR_ACCESS_DENIED:
            BOOST_LOG(warning) << "Administrator privileges are required to install Steam Streaming Speakers"sv;
            break;
          case ERROR_FILE_NOT_FOUND:
          case ERROR_PATH_NOT_FOUND:
            BOOST_LOG(info) << "Steam audio drivers not found. This is expected if you don't have Steam installed."sv;
            break;
          default:
            BOOST_LOG(warning) << "Failed to install Steam audio drivers: "sv << err;
            break;
        }

        return false;
      }
#else
      BOOST_LOG(warning) << "Unable to install Steam Streaming Speakers on unknown architecture"sv;
      return false;
#endif
    }

    int init() {
      auto status = CoCreateInstance(
        CLSID_CPolicyConfigClient,
        nullptr,
        CLSCTX_ALL,
        IID_IPolicyConfig,
        (void **) &policy
      );

      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't create audio policy config: [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      status = CoCreateInstance(
        CLSID_MMDeviceEnumerator,
        nullptr,
        CLSCTX_ALL,
        IID_IMMDeviceEnumerator,
        (void **) &device_enum
      );

      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't create Device Enumerator: [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      return 0;
    }

    ~audio_control_t() override = default;

    policy_t policy;
    audio::device_enum_t device_enum;
    role_policy_t roles_;
    std::string assigned_sink;
    std::wstring capture_device_id;
  };
}  // namespace platf::audio

namespace platf {

  // It's not big enough to justify it's own source file :/
  namespace dxgi {
    int init();
  }

  std::unique_ptr<audio_control_t> audio_control() {
    auto control = std::make_unique<audio::audio_control_t>();

    if (control->init()) {
      return nullptr;
    }

    // Heal an interrupted visibility transition before any enumeration. A
    // hidden endpoint is invisible to DEVICE_STATE_ACTIVE lookups, so without
    // this it would never be found again and could even trigger a pointless
    // driver reinstall below.
    control->recover_interrupted_visibility_transition();

    // Install Steam Streaming Speakers if needed. We do this during audio_control() to ensure
    // the sink information returned includes the new Steam Streaming Speakers device.
    if (config::audio.install_steam_drivers && !control->find_device_id(control->match_steam_speakers())) {
      // This is best effort. Don't fail if it doesn't work.
      control->install_steam_audio_drivers();
    }

    return control;
  }

  std::unique_ptr<deinit_t> init() {
    if (dxgi::init()) {
      return nullptr;
    }

    // Mouse Keys changes outlive the process for the Windows session.
    recover_mouse_keys();

    // Initialize COM
    auto co_init = std::make_unique<platf::audio::co_init_t>();

    // If Steam Streaming Speakers are currently the default audio device,
    // change the default to something else (if another device is available).
    audio::audio_control_t audio_ctrl;
    if (audio_ctrl.init() == 0) {
      // Recover an endpoint left hidden by an interrupted visibility
      // transition (crash, watchdog kill, or shutdown mid-fallback) before
      // touching the default device.
      audio_ctrl.recover_interrupted_visibility_transition();
      audio_ctrl.reset_default_device_no_wait();
    }

    return co_init;
  }
}  // namespace platf

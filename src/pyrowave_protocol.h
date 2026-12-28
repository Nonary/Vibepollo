/**
 * @file src/pyrowave_protocol.h
 * @brief Wire constants for PyroWave over the GameStream/Sunshine protocol.
 *
 * See docs/pyrowave-protocol.md. The host uses the values reserved by
 * moonlight-common-c #179, which postdate the bundled version.
 */
#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace pyrowave::protocol {
  // ServerCodecModeSupport bits advertised in /serverinfo.
  constexpr std::uint32_t CAPABILITY_8BIT_420 = 0x08000000;
  constexpr std::uint32_t CAPABILITY_8BIT_444 = 0x10000000;
  constexpr std::uint32_t CAPABILITY_10BIT_420 = 0x20000000;
  constexpr std::uint32_t CAPABILITY_10BIT_444 = 0x40000000;
  constexpr std::uint32_t SERVER_CODEC_MODE_MASK = CAPABILITY_8BIT_420 | CAPABILITY_8BIT_444 | CAPABILITY_10BIT_420 | CAPABILITY_10BIT_444;
  constexpr std::uint32_t LEGACY_SERVER_CODEC_MODE_MASK = 0x07800000;
  // Clients parse ServerCodecModeSupport as a signed 32-bit integer.
  static_assert(((SERVER_CODEC_MODE_MASK | LEGACY_SERVER_CODEC_MODE_MASK) & 0x80000000) == 0);

  /// Internal videoFormat used by capture, encoding, and packetization.
  constexpr int BITSTREAM_FORMAT = 3;

  /// RTSP ANNOUNCE x-nv-vqos[0].bitStreamFormat values for PyroWave.
  constexpr int WIRE_BITSTREAM_FORMAT = 100;
  constexpr int LEGACY_WIRE_BITSTREAM_FORMAT = 3;

  /// Translate supported wire formats before the request reaches encoder selection.
  inline std::optional<int> session_video_format(std::string_view value, bool legacy_enabled) {
    if (value.empty()) {
      return std::nullopt;
    }
    int wire_format = 0;
    const auto end = value.data() + value.size();
    const auto [ptr, ec] = std::from_chars(value.data(), end, wire_format);
    if (ec != std::errc {} || ptr != end) {
      return std::nullopt;
    }
    switch (wire_format) {
      case 0:  // H.264
      case 1:  // HEVC
      case 2:  // AV1
        return wire_format;
      case WIRE_BITSTREAM_FORMAT:
        return BITSTREAM_FORMAT;
      case LEGACY_WIRE_BITSTREAM_FORMAT:
        if (legacy_enabled) {
          return BITSTREAM_FORMAT;
        }
        break;
    }
    return std::nullopt;
  }

  /// GameStream compatibility identifier for the original and frozen v1 bitstream.
  constexpr std::string_view BITSTREAM_ID = "186f0393";

  /// RTSP DESCRIBE capability marker. No RTP payload type 99 is ever sent.
  constexpr std::string_view DESCRIBE_RTPMAP = "a=rtpmap:99 PYROWAVE/90000";
  /// RTSP DESCRIBE attribute carrying BITSTREAM_ID.
  constexpr std::string_view DESCRIBE_BITSTREAM_ATTRIBUTE = "a=x-ss-pyrowave.bitstream:";

  // RTSP ANNOUNCE attributes sent by PyroWave clients.
  constexpr std::string_view ANNOUNCE_ADAPTIVE_FEC = "x-ss-video[0].pyrowaveAdaptiveFec";  ///< Aurora; presence selects record framing
  constexpr std::string_view ANNOUNCE_ADAPTIVE_BITRATE = "x-ss-video[0].pyrowaveAdaptiveBitrate";  ///< Aurora
  constexpr std::string_view ANNOUNCE_FEATURES = "x-ss-video[0].pyrowaveFeatures";  ///< Bitmask of FEATURE_*

  /// Client parses record framing with padding records. Record-framed frames are
  /// always laid out for partial decoding, so no bit asks for that (0x2, once
  /// reserved for it, is ignored).
  constexpr std::uint32_t FEATURE_RECORD_FRAMING = 0x1;

  /// First word of an in-band padding record: `0xFFFFFFFF, N, N zero words`.
  constexpr std::uint32_t PADDING_MAGIC = 0xFFFFFFFFu;
  /// Size of the smallest padding record (magic and count, no zero words).
  constexpr std::size_t PADDING_RECORD_MIN_BYTES = 8;

  /// PyroWave packet boundary used for the length-prefixed compatibility framing.
  constexpr std::size_t LENGTH_PREFIXED_PACKET_BOUNDARY = 1024;

  /// Video payload bytes per RTP shard are `packetSize - SHARD_OVERHEAD_BYTES`
  /// (stream.cpp: blocksize = packetSize + MAX_RTP_HEADER_SIZE, minus the 32-byte
  /// video_packet_raw_t header). stream.cpp static_asserts this.
  constexpr int SHARD_OVERHEAD_BYTES = 16;
  /// The short frame header occupies the start of the first shard's payload.
  constexpr std::size_t FRAME_HEADER_BYTES = 8;
  constexpr std::size_t CAPTURE_TIMING_BYTES = sizeof(std::uint64_t);

  constexpr std::size_t frame_header_bytes(bool capture_timing) {
    return FRAME_HEADER_BYTES + (capture_timing ? CAPTURE_TIMING_BYTES : 0);
  }

  /// `NV_VIDEO_PACKET::extraFlags` bit set on a record-framed shard whose frame data
  /// starts with a record, where a client that lost a record header resumes parsing.
  constexpr std::uint8_t EXTRA_FLAG_RECORD_START = 0x80;
  /// The video header has two bits for the block count and ten for data shards.
  constexpr std::size_t MAX_FEC_BLOCKS = 1u << 2;
  constexpr std::size_t MAX_DATA_SHARDS_PER_BLOCK = (1u << 10) - 1;
  /// PyroWave headers contain two 32-bit words.
  constexpr std::size_t SEQUENCE_HEADER_BYTES = 2 * sizeof(std::uint32_t);
  constexpr std::size_t BLOCK_HEADER_BYTES = 2 * sizeof(std::uint32_t);
}  // namespace pyrowave::protocol

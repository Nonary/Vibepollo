#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cmath>

// Keep identical in Vibeshine and Moonlight. Wire budgets include Ethernet
// preamble/gap/FCS, IPv6, UDP, RTP and encrypted-video headers.
namespace pyrowave::bandwidth {
struct transport_t {
    int packetsize = 1392;
    int critical_fec_percentage = 20;
    std::size_t min_parity_shards = 2;
    std::size_t envelope_bytes = 0;
};
constexpr std::size_t wire_overhead = 134;
constexpr std::size_t frame_header = 8;
constexpr double audio_control_kbps = 3572; // 8 HQ channels, 50% audio FEC + control.
constexpr double delivery_target_ms = 4.0;

// The critical prefix and its parity must fit in one 255-shard block.
inline std::size_t protected_data_capacity(std::size_t packets, const transport_t& t) {
    packets = (std::min)(packets, std::size_t(255));
    if (t.critical_fec_percentage <= 0 || packets <= t.min_parity_shards) return 0;
    return (std::min)(packets - t.min_parity_shards,
                      packets * 100 / (100 + std::size_t(t.critical_fec_percentage)));
}
inline std::size_t max_critical_parity(const transport_t& t, std::size_t data = 255) {
    const auto critical = (std::min)(data, protected_data_capacity(255, t));
    if (!critical) return 0;
    return (std::max)((critical * std::size_t(t.critical_fec_percentage) + 99) / 100, t.min_parity_shards);
}
inline std::size_t image_bytes(std::size_t wire_bytes, const transport_t& t) {
    if (t.packetsize <= 16) return 0;
    const auto packets = wire_bytes / (std::size_t(t.packetsize) + wire_overhead);
    const auto full_block_parity = max_critical_parity(t);
    // A small frame needs parity for at most its own data. Larger frames
    // reserve the maximum critical block and can fill the rest with detail.
    const auto data_packets = (std::max)(protected_data_capacity(packets, t),
                                         packets - (std::min)(packets, full_block_parity));
    const auto data = data_packets * std::size_t(t.packetsize - 16);
    const auto headers = frame_header + t.envelope_bytes;
    return data > headers ? (data - headers) & ~std::size_t(3) : 0;
}
inline std::size_t wire_bytes(std::size_t image, const transport_t& t) {
    if (t.packetsize <= 16 || !image) return 0;
    const auto payload = std::size_t(t.packetsize - 16);
    const auto aligned_image = (image + 3) & ~std::size_t(3);
    const auto data = (aligned_image + frame_header + t.envelope_bytes + payload - 1) / payload;
    // Reserve only one critical block, never a percentage of every detail byte.
    return (data + max_critical_parity(t, data)) * (std::size_t(t.packetsize) + wire_overhead);
}
inline double image_kbps(double total_kbps, int fps, const transport_t& t) {
    if (fps <= 0 || total_kbps <= audio_control_kbps) return 0;
    return image_bytes(std::size_t((total_kbps - audio_control_kbps) * 125 / fps), t) * fps / 125.0;
}
inline double total_kbps(double image_kbps, int fps, const transport_t& t) {
    if (fps <= 0 || image_kbps <= 0) return 0;
    return wire_bytes(std::size_t(std::ceil(image_kbps * 125 / fps)), t) * fps / 125.0 + audio_control_kbps;
}
inline double wire_ms(double total_kbps, int fps, double link_mbps) {
    if (fps <= 0 || link_mbps <= 0) return INFINITY;
    return total_kbps / (fps * link_mbps);
}
inline std::uint64_t pacing_link_bps(std::uint64_t host, std::uint64_t receiver) {
    return host && receiver ? (std::min)(host, receiver) : (std::max)(host, receiver);
}
inline double paced_link_mbps(double measured_mbps, const transport_t& t) {
    if (measured_mbps <= 0 || t.packetsize <= 16) return 0;
    const auto bytes = t.packetsize + wire_overhead;
    // Sender paces whole packets in 1 ms groups. Include that quantization.
    return std::floor(measured_mbps * 1000 / (8 * bytes)) * 8 * bytes / 1000;
}
} // namespace pyrowave::bandwidth

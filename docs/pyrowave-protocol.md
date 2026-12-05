# PyroWave streaming with Vibepollo

Vibepollo streams [PyroWave](https://github.com/Themaister/pyrowave), Hans-Kristian
Arntzen's intra-only GPU wavelet codec, over its normal video stream. To use
PyroWave or VRR playback with Vibepollo, install Nonary's
[VRR Moonlight Client fork](https://github.com/Nonary/moonlight-qt). Select PyroWave
explicitly in that client's codec settings; stock Moonlight does not support it.
Every frame decodes independently, so a lost frame never needs a keyframe request.
PyroWave needs substantial bandwidth and is intended for wired LANs; processing
and delivery costs depend on the device, format, and scene.

The same document lives in both repositories (`moonlight-qt/docs/pyrowave-protocol.md`
and `Vibepollo/docs/pyrowave-protocol.md`). Change both together.

## Codec library and bitstream version

Both ends vendor upstream PyroWave at the same commit through
`pyrowave/vendor-pyrowave.ps1` (moonlight-qt) and `third-party/pyrowave`
(Vibepollo); see `VENDOR.txt`. The current library implements the frozen upstream v1 bitstream. Hosts and clients retain the original wire identifier so previously deployed peers can negotiate the same format.

| Name | Value |
|---|---|
| `PYROWAVE_BITSTREAM_ID` | `186f0393` (GameStream compatibility identifier for this bitstream) |

Local patches retain the native bitstream layout. The deterministic-padding encoder patch
initializes unused sign bits and word-alignment bytes so identical coefficients
produce identical records; decoded coefficient values remain unchanged.

## Negotiation

Vibepollo and the VRR Moonlight Client use the capability and format constants
below to negotiate PyroWave profiles and framing. See "Compatibility" for client
requirements.

### `/serverinfo`

The host ORs these bits into `ServerCodecModeSupport` when PyroWave encoding works
on the capture adapter:

For a paired HTTPS `/serverinfo` request, a capable host also returns
`PyroWaveHostLinkMbps` (zero if its outbound route is not a known physical wired
link), `PyroWaveBandwidthProbeBytes=33554432`, and
`PyroWaveCriticalFecPercentage` (the configured 0..255% critical-block parity
rate, including 0 for disabled). The link number is the host's
local transmit speed, not measured end-to-end throughput. Linux and Windows
resolve the route to the requesting client; Linux ignores virtual, wireless,
half-duplex and inactive interfaces.

The legacy 32 MiB HTTPS download probe remains available for old clients.
New calibration uses authenticated UDP probes to measure loss and stability;
see [FEC-inclusive recommendations](#fec-inclusive-recommendations-and-udp-calibration).

An older paired client can GET `/pyrowave-bandwidth-probe` over its pinned HTTPS
connection. It receives exactly 32 MiB of fixed binary payload
to time. Its HTTPS calibration discards a warm-up and uses the slowest of three measurements,
then reserves 20% for record padding, audio, input and contention. It separately
deducts critical-block parity at the selected FPS and packet wire overhead
before grading the remaining video bitrate. Parity is bounded by the host's
255-shard Reed-Solomon block and two-parity minimum. An older host without the
FEC field uses the maximum parity across all supported settings; the summary
labels the unknown setting. The result is a bulk
host-to-client throughput estimate. It does not prove that live UDP bursts will
avoid packet loss, so calibration remains a recommendation rather than a stream
quality guarantee.

| Bit | Value | Meaning |
|---|---|---|
| `SCM_PYROWAVE` | `0x08000000` | 8-bit 4:2:0 |
| `SCM_PYROWAVE_444` | `0x10000000` | 8-bit 4:4:4 |
| `SCM_PYROWAVE_HDR10` | `0x20000000` | 10-bit 4:2:0 (HDR10 when the display is HDR) |
| `SCM_PYROWAVE_HDR10_444` | `0x40000000` | 10-bit 4:4:4 |

Bit 31 is never used: clients parse `ServerCodecModeSupport` into a signed 32-bit
`int`, and a value with bit 31 set fails to parse. See "Bit move and transition"
for the pre-move values (`0x00800000`-`0x04000000`), which hosts still advertise.

`SCM_MASK_10BIT` gains the two HDR10 bits and `SCM_MASK_YUV444` the two 4:4:4 bits.

Client-local format constants (moonlight-common-c `Limelight.h`, never on the wire):

| Constant | Value |
|---|---|
| `VIDEO_FORMAT_PYROWAVE` | `0x01000000` |
| `VIDEO_FORMAT_PYROWAVE_444` | `0x02000000` |
| `VIDEO_FORMAT_PYROWAVE_HDR10` | `0x04000000` |
| `VIDEO_FORMAT_PYROWAVE_HDR10_444` | `0x08000000` |
| `VIDEO_FORMAT_MASK_PYROWAVE` | `0x0F000000` |
| `VIDEO_FORMAT_MASK_10BIT` | `0x0C00AA00` (upstream `0x0000AA00` plus `0x04000000 \| 0x08000000`) |
| `VIDEO_FORMAT_MASK_YUV444` | `0x0A00CC04` (upstream `0x0000CC04` plus `0x02000000 \| 0x08000000`) |

The previous values (`0x010000`-`0x080000`) overlap moonlight-common-c's
`VIDEO_FORMAT_MPEG2 = 0x00010000` and `VIDEO_FORMAT_H263P = 0x00040000`.

Extending the two masks makes the existing SDP and `/launch` code emit
`chromaSamplingType=1`, `dynamicRangeMode=1` and `hdrMode=1` for the matching
PyroWave profiles without further changes.

### RTSP DESCRIBE (host to client)

```
a=rtpmap:99 PYROWAVE/90000
a=x-ss-pyrowave.bitstream:186f0393
```

The `rtpmap` line is a capability marker only; no RTP payload type 99 is sent.
The VRR Moonlight Client selects PyroWave only when the user chose the
PyroWave codec and `ServerCodecModeSupport` has `SCM_PYROWAVE`. It picks the best
mutual profile: HDR10 4:4:4, HDR10, 4:4:4, then 8-bit 4:2:0. PyroWave is never
chosen automatically, since it needs a wired link with hundreds of Mbps to spare.

### RTSP ANNOUNCE (client to host)

| Attribute | Value |
|---|---|
| `x-nv-vqos[0].bitStreamFormat` | `100` (PyroWave; upstream uses 0-4 for H.264/HEVC/AV1/MPEG-2/H.263+). Pre-move clients send `3`. |
| `x-ss-video[0].chromaSamplingType` | `1` for 4:4:4, else `0` (stock attribute) |
| `x-nv-video[0].dynamicRangeMode` | `1` for 10-bit, else `0` (stock attribute) |
| `x-ss-video[0].pyrowaveAdaptiveFec` | `0` (its presence selects record framing) |
| `x-ss-video[0].pyrowaveAdaptiveBitrate` | `0` |
| `x-ss-video[0].pyrowaveFeatures` | bitmask, below |

`pyrowaveFeatures` bits:

| Bit | Name | Meaning |
|---|---|---|
| `0x1` | `PYROWAVE_FEATURE_RECORD_FRAMING` | Client parses record framing with padding records. |

`0x2` was once reserved for partial-frame decoding. No bit is needed: ordinary
record-framed frames use the partial-recovery layout when the negotiated packet size supports
record alignment (see "Record framing"), and Vibepollo ignores `0x2`.

The host rejects `bitStreamFormat=100` (or the legacy `3`) with `400 BAD REQUEST` when PyroWave is
unavailable, like HEVC/AV1. The former compression and Hybrid transports are
retired: the host no longer advertises `PyroWaveCompressionVersion`, and explicit
nonzero `pyrowaveCompression` or `pyrowaveHybrid` requests are rejected. Clients
must use native PyroWave framing. The former feature bits `0x4` and `0x8` do not
enable a transport mode.

Colour: the stock `x-nv-video[0].encoderCscMode` selects range and SDR matrix
exactly as for the other codecs. 10-bit streams on an HDR display use BT.2020 PQ
unless 10-bit SDR is preferred or SDR is forced; those streams use the SDR matrix.
The host keeps sending the usual HDR mode and metadata control messages.

### Bit move and transition

Upstream Sunshine ([#5194](https://github.com/LizardByte/Sunshine/pull/5194)) and
moonlight-common-c (`b4ee1ce`, #175) added MPEG-2 and H.263+ on values PyroWave
already used:

| Upstream | Value | Former PyroWave meaning |
|---|---|---|
| `SCM_MPEG2` | `0x00800000` | `SCM_PYROWAVE` |
| `SCM_H263P` | `0x02000000` | `SCM_PYROWAVE_HDR10` |
| `bitStreamFormat` MPEG-2 | `3` | PyroWave |
| `VIDEO_FORMAT_MPEG2` | `0x00010000` | `VIDEO_FORMAT_PYROWAVE` |
| `VIDEO_FORMAT_H263P` | `0x00040000` | `VIDEO_FORMAT_PYROWAVE_HDR10` |

PyroWave therefore moved to the values above. During the transition:

- **Hosts** advertise both the new bits and the legacy bits (`0x00800000`,
  `0x01000000`, `0x02000000`, `0x04000000`), and accept both `bitStreamFormat=100`
  and `3` as PyroWave. A host must stop advertising the legacy bits, and stop
  reading `3` as PyroWave, before it ever advertises MPEG-2 or H.263+.
- **Clients** check the new bits first. They may fall back to the legacy bits only
  when the DESCRIBE reply also carries `a=rtpmap:99 PYROWAVE/90000` and a matching
  `a=x-ss-pyrowave.bitstream`, which an MPEG-2 host never sends. A client sends
  `bitStreamFormat=100` when the host advertised a new bit, and `3` only to a host
  that advertised legacy bits alone.
- The DESCRIBE markers are unchanged and remain the authoritative PyroWave signal.

## Frames

PyroWave frames use Vibepollo's existing video transport: RTP, the
`NV_VIDEO_PACKET` header and FEC block layout (up to four blocks), optional
AES-GCM, and a short frame header in front of the first payload. The base header
is 8 bytes, with an optional timestamp when both peers negotiate capture timing. The frame
header `frameType` is always `2` (IDR). moonlight-common-c trims the last payload
to `lastPayloadLen` as it does for AV1. The host ignores IDR and
reference-invalidation requests for PyroWave sessions.

### Capture timing

The host advertises `x-ss-video.captureTiming:1` in DESCRIBE. The client opts
in with `x-ml-video.captureTiming:1` in ANNOUNCE. For any codec, the opt-in
appends an unsigned little-endian 64-bit host-monotonic capture-start timestamp
to the eight-byte short frame header. The timestamp is in microseconds, with
zero for unavailable. The extra bytes count toward payload length, shard
alignment, FEC, and encryption. The RTP timestamp retains its presentation
semantics.

On the session control channel, unsequenced message `0x5510` carries the
client's monotonic send timestamp. The `0x5511` reply carries that timestamp
followed by host receive and send timestamps from the same clock as capture.
Each field is an unsigned little-endian 64-bit microsecond count. The client
records its own receipt time to estimate the host clock offset.

Every PyroWave frame is independent, so a lost packet costs at most
that frame, and with record framing usually only the detail it carried (see
"Partial frames"). The coarsest wavelet level is required for decoding. With aligned record framing and
`pyrowave_critical_fec_percentage > 0`, its leading shards receive parity at that
percentage, with at least two parity shards. Protection is skipped if the critical
data and parity cannot fit in one Reed-Solomon block of 255 shards. Length-prefixed
frames and ordinary record frames without shard alignment have no critical prefix and
receive no parity. `fec_percentage` does not apply to PyroWave. Finer detail
normally has no parity, but the host can protect it alongside the critical data
when sustained low frame rates make loss-induced flicker more visible.

For record framing with `pyrowave_critical_fec_percentage > 0`, the encoded image
budget is capped at the encoder bitrate divided by the negotiated frame rate.
At session setup, the host derives the encoder bitrate from the client's requested
bandwidth budget after allowing for audio, packet overhead and control traffic.
A frame-rate drop leaves bandwidth available for protection instead of making
each encoded image larger. For example, an encoder bitrate of 800 Mbps at 120 FPS
allows about 0.83 MB of encoded data per frame; that ceiling remains about 0.83 MB
at 60 or 30 FPS. Faster-than-negotiated submissions still receive a smaller
elapsed-time budget.

The adaptive policy requires at least 250 ms of frames below negotiated FPS with at
least 75% unchanged encoded record bytes. It compares records by block ID,
ignoring sequence numbers, padding and packing order. This is a conservative
proxy for picture activity, not a pixel motion measurement: changes in encoder
quantization count as changes too. A 1% timing tolerance ignores small cadence
noise. The requested detail parity percentage is
`min(50, 100 * (negotiated FPS / observed FPS - 1))`. Thus a 120 FPS session
requests about 9% at 110 FPS, 20% at 100 FPS, 33% at 90 FPS and 50% at 80 FPS or
below. This cap is independent of the critical block's configured parity rate;
the critical rate remains unchanged. Motion or a return to negotiated cadence disables extra
protection immediately; cadence smoothing and the entry delay avoid reacting to
isolated hitches.

Extra parity uses only unused bytes from the current bitrate allowance, after
accounting for data, baseline parity, network headers and encryption. The
allowance uses the smaller of the current and smoothed frame intervals, capped
at 50 ms, without accumulating idle credit. A frame that already fills its
allowance gets no extra parity. This limits overhead against the configured
bitrate; it does not estimate available downstream network capacity.
Unused bandwidth beyond useful parity is left idle; the sender does not try to
fill the configured bitrate after a cadence drop.

The 50% cap corresponds to an ideal one-third missing-packet tolerance within a
fully protected block, not a guarantee at one-third average network loss. The
planner may select less parity or protect only part of the detail to satisfy
the wire budget and the four-block limit.

The planner prefers protecting all finer detail, reducing its parity percentage
if necessary. Frames too large for that receive partial coverage: first by
extending the critical block, then adding protected detail blocks where space
allows. Every protected block stays within the Reed-Solomon limit of 255 data
plus parity packets, and the frame still fits four blocks. The announced
critical packet count continues to describe only the required coarse data.
No new client protocol is needed. Setting `pyrowave_critical_fec_percentage=0`
also disables adaptive detail FEC; length-prefixed clients keep their existing
behavior. The debug statistic `PyroWave: detail packets protected` reports actual
coverage after budget and block limits, rather than just the requested rate.

The last two bytes of the 8-byte short frame header carry the little-endian
critical-packet count, zero when unknown. In record framing,
`NV_VIDEO_PACKET.extraFlags` bit `0x80` marks payloads beginning with a record;
the first packet always does. Unknown clients ignore these extensions.

The frame is split into at most four blocks. The host caps a frame at 3000
packets when critical FEC is on and 4000 when it is off. The codec budget and
record padding honor this limit and the negotiated packet size. PyroWave
refreshes the routed link speed every two seconds for pacing; if it is unavailable,
pacing follows packet demand and stream bitrate. `pyrowave_send_rate_mbps`
is ignored. Other codecs retain their existing pacing and FEC settings.

When sending falls behind, a newly encoded PyroWave frame replaces that
session's pending frame in the send queue. The frame already being sent
completes, and other sessions keep their queue positions.

### Record framing (host default for PyroWave-aware clients)

Used when the client sent
`x-ss-video[0].pyrowaveAdaptiveFec` or `pyrowaveFeatures & 0x1`. The frame payload
is a concatenation of 32-bit
little-endian records:

1. A PyroWave `BitstreamSequenceHeader` (8 bytes, `extended = 1`, `code = 0`),
   first in the frame, with the negotiated width, height and chroma resolution and
   `total_blocks` equal to the number of block records in the frame.
2. PyroWave block records (`BitstreamHeader` + payload, `payload_words` words
   including the header, `sequence` equal to the sequence header's), in any order.
   PyroWave places blocks by `block_index`.
3. Padding records, anywhere between other records:
   `0xFFFFFFFF`, a word count `N`, then `N` zero words (`8 + 4N` bytes). Decoded as a
   sequence header this would be an impossible 16384-pixel width with code 3, so it
   cannot be confused with real data.

Layout: the RTP layer splits the frame into payloads of `packetSize - 16` bytes
(1376 for the usual 1392-byte packets); the first payload also carries the 8-byte
frame header, so its frame data ends 8 bytes early. Alignment requires this payload
size to be a multiple of four and at least 24 bytes. Otherwise (for example, with
1390-byte packets), the host copies the encoder's records without reordering or
padding and reports no critical prefix. The layout below applies when alignment
is available. After the sequence header our host sends two groups:

1. PyroWave's coarsest wavelet level: block indices below
   `12 * ceil(W / 32) * ceil(H / 32)`, where `W` and `H` are the frame's width and
   height rounded up to 32 pixels (at least 128), divided by 32. PyroWave indexes
   these first. They end in the last critical packet.
2. All other records.

Within each group, oversized records (too large to share a payload with a padding
record: more than a payload less 8 bytes) come first, in encoder order, and span
payloads; a minimal padding record goes before one that would otherwise end 4 bytes
before a payload boundary. The group's other records follow, packed first-fit: when
the next record does not fit the rest of a payload, a later record of the group
that does fills it, and padding fills it only when none fits (well under 1% of the
frame in practice, against 16-21% if records kept strict encoder order). None of
them crosses a payload boundary, and no 4-byte remainder (too small for a padding
record) is left, so every payload after the second group's oversized records starts
with a record.

Receivers must not rely on this layout to parse a complete frame: they parse
records sequentially and accept straddling records and padding anywhere. Only
partial-frame recovery depends on it.

Receivers must reject a block record whose `payload_words` is smaller than 2 (the
header itself), a record that runs past the end of the frame, a sequence header
whose size or chroma resolution differs from the negotiated stream, a second
sequence header, a block record before the sequence header or with another
`sequence`, and `block_index` values outside the frame. A rejected frame is
dropped; the next frame is independent.

Vibepollo sends complete, independent frames. It never sends conditional
replenishment records (sequence code 1 "keep previous" frames or header-only zero
blocks), which upstream PyroWave does not decode.

### Length-prefixed framing (compatibility)

Used for clients that request PyroWave without either attribute above (the
azafrob/andygrundman/dimizago Moonlight PyroWave clients, including Moonlight
PyroWave for Xbox):

```
[u32 LE packet_count] { [u32 LE size] [size bytes: PyroWave packet] } * packet_count
```

Each PyroWave packet is the output of `pyrowave_encoder_packetize` with a 1024-byte
boundary; packet 0 starts with the sequence header.

Our client detects the framing per frame: a record-framed frame starts with a
sequence header, whose first word has bit 31 (`extended`) set, while a packet count
never does.

## Decoding

The decoder is cleared before every frame (`pyrowave_decoder_clear`), all records
are pushed, and the frame is decoded when `pyrowave_decoder_decode_is_ready`
reports it complete. Clearing per frame keeps PyroWave's 3-bit sequence counter from
discarding frames after four or more consecutive network drops.

### Partial frames

Our client decodes a record-framed frame that lost packets, including independently
compressed detail groups.
moonlight-common-c
first repairs what parity can (critical packets and any protected detail). It does not drop a PyroWave
frame whose FEC block cannot complete: once the next block or frame starts
arriving, each missing data packet is replaced by zeros and delivered as a
`BUFFER_TYPE_LOST` buffer. Once its final data packet has arrived, a final block
without parity can also complete after 1 ms of packet silence, without waiting
for the next frame. The final packet is identified by its sequence position in
the announced data-packet count; an EOF flag on an earlier packet is insufficient. When the client
reports that the frame's VRR slot is nearer than that
(`LiSetVideoReassemblyDeadlineCallback()`), the silence shrinks to the slot, but
never below 250 us after the last unique packet. This requires a
record-start flag, the short frame header's nonzero critical packet count, and
all packets in that critical prefix to be present. Unique arrivals renew the
deadline, including reordered packets; duplicates do not. The receiver drains
queued socket data before expiring the deadline. If the final data packet is
absent, no silence deadline is armed: the frame waits for its remaining data or
the next frame boundary. This prevents host batch/pacing gaps from becoming
artificial loss. A genuinely lost tail may therefore delay partial delivery
until the next frame. Interior detail arriving after expiry is discarded,
trading a bounded reorder allowance for prompt partial-frame delivery. Parity-bearing
blocks and unknown or incomplete critical prefixes retain boundary-based
recovery. The frame is still dropped when its first packet
(sequence header) or a whole FEC block is missing, which parity on the critical
block makes rare. Packets flagged `0x80` arrive as `BUFFER_TYPE_RECORD_START`
buffers, and the critical packet count as `DECODE_UNIT.pyrowaveCriticalPackets`.

The parser skips every record that lost a byte. A record whose header arrived but
whose payload did not has a known end, so parsing continues after it. When a
header itself was lost, parsing resumes at the next received payload flagged as
starting with a record. Without these flags, it resumes at the
next received payload only once a finer record of ordinary size (one that fits a
payload with 8 bytes to spare) was seen inside a single payload, which the layout
above makes a record boundary; before that the rest of the frame is given up.

The coarsest level is intact when none of the announced critical packets was lost
(without an announcement: when no loss came before the first finer record). The
frame is then decoded however many finer records were lost
(`pyrowave_decoder_decode_is_ready_with_sideband` with no pristine-band or
received-ratio requirement); missing finer blocks decode as zero coefficients, which blurs their
area for that frame. Losing the packets right after the critical ones blurs the
most, since they hold the next-coarsest level. PyroWave's own pristine-band check
is not used because it cannot tell a lost block from an all-zero block that was
never sent.

Length-prefixed frames with any loss lose the frame. Record-framed partial
recovery depends on the alignment and record-start flags described above.

Output planes are three single-channel UNORM images (R8 for 8-bit streams, R16 for
10-bit): full-resolution Y, and Cb/Cr at half resolution in each direction for
4:2:0. Sample values are normalized code values `code / (2^N - 1)` with `N` = 8 or
10, in the negotiated range and matrix. 4:2:0 chroma is sited at the center of each
2x2 luma quad.

## Rate control

Moonlight sends the total wire budget in `x-ml-video.configuredBitrateKbps`.
The host reserves negotiated audio, audio parity and control at RTSP setup. Record-framed encoders then reduce the image budget to reserve
baseline critical FEC, whole-packet rounding, and packet headers (conservatively
including IPv6 and encryption). Only the critical block's maximum feasible parity
is reserved; finer detail is not charged the critical FEC percentage. Record padding fits within the reduced image
budget; if padding cannot fit, coarse records still lead the frame and retain FEC.
The initial per-frame byte budget uses the negotiated frame rate. With record
framing and FEC enabled, subsequent image budgets use the smaller of that interval
and the elapsed time between encoding attempts, including repeated images.
Slower submissions therefore keep the same encoded image ceiling and make room
for adaptive detail FEC. Disabling FEC or using length-prefixed compatibility
framing retains elapsed-time image budgets. Dynamic bitrate changes update the
ceiling using the new bitrate and the original negotiated FPS. The negotiated
transport capacity also bounds the budget. Budgets are rounded
down to codec words; a budget too small for the codec headers skips that attempt.
Length-prefixed compatibility framing retains its existing overhead accounting.

When no new capture arrives, the host re-encodes the last image. The default
`minimum_fps_target` is 20 FPS, capped at the negotiated frame rate. At stream
rates of 20 FPS or higher, this gives a 50 ms capture wait. Explicitly setting
`minimum_fps_target = 0` uses one negotiated frame interval instead; positive
values set the target, capped at the negotiated frame rate. These are capture
wait budgets, not guarantees of exact frame arrival timing. Capture mutex waits
are also bounded by the negotiated frame interval. Packetizer storage follows
the codec's reported bitstream buffer size plus its sequence header.

The author's 35 dB PSNR-HVS-M-H curve estimates the **encoded image bitrate**
at a viewing distance of twice the screen height. Moonlight also applies his
approximate 1.2× HDR10 allowance. The image target scales with FPS.
[Themaister's bitrate evaluation](https://github.com/Themaister/pyrowave/blob/master/eval-results/objective-bitrate-evaluation.md)

Moonlight's bitrate setting is the **total wire budget**. The automatic default
rounds the image target up to the 5 Mbps calibration step, budgets critical
parity and transport overhead, then rounds up to the next supported wire rate.
These examples use 1392-byte LAN packets, 20% critical FEC, at least two parity
shards, and the conservative audio/control reserve. The calculation allows for
both clear and encrypted packet layouts and the capture timestamp.

| Format | Model image rate | Moonlight default |
|---|---:|---:|
| 1080p60 4:2:0 SDR | 220 Mbps | 285 Mbps |
| 1440p60 4:2:0 SDR | 289 Mbps | 360 Mbps |
| 4K60 4:2:0 SDR | 291 Mbps | 365 Mbps |
| 4K116 4:4:4 HDR10 | 728 Mbps | 880 Mbps |
| 4K120 4:4:4 HDR10 | 753 Mbps | 910 Mbps |

At launch, automatic bitrate uses the host's advertised critical FEC and the
estimated packet size for the route. Calibration also checks the capacity of
the connection and decoder. Manual and calibrated rates already include overhead.

## Compatibility

| Client connecting to Vibepollo | Result |
|---|---|
| Nonary's [VRR Moonlight Client fork](https://github.com/Nonary/moonlight-qt) | Recommended for PyroWave and VRR playback. Uses record framing and partial-frame recovery with the matching vendored bitstream. |
| Aurora client | Negotiates PyroWave, record framing. Its decoder is an older WiVRn-derived PyroWave; frames decode only if its bitstream matches `186f0393`. |
| Xbox / azafrob-protocol client | Negotiates PyroWave, length-prefixed framing. Bitstream compatibility depends on its PyroWave commit. |
| Stock Moonlight | Never sees PyroWave; negotiates H.264/HEVC/AV1 as before. |

## FEC-inclusive recommendations and UDP calibration

Paired server info advertises `PyroWaveWireBudgetVersion=1`,
`PyroWaveCriticalFecPercentage`, `PyroWaveMinParityShards=2`, and
`PyroWaveUdpProbeVersion=1` and `PyroWaveUdpHandshakeVersion=1`. The bitrate applied by calibration is a total
wire allowance. `pyrowavebandwidth.h` (Moonlight) and `pyrowave_bandwidth.h`
(Vibeshine) share the conversion between it and the image allowance: reserve
one maximum feasible critical FEC block, packet rounding, IPv6, encryption,
Ethernet overhead, and 3572 kbps for up to eight high-quality audio channels,
audio parity and control. Adaptive detail parity spends unused cadence budget
inside this allowance; it is not another blanket 50% charge. Quality labels
use the remaining image allowance against the author's 35 dB recommendation.

The paired client requests `/pyrowave-udp-probe?kbps=...&port=...&packetsize=...&token=...`
over pinned HTTPS. Parameters are 5000–3000000 kbps, a nonprivileged UDP port,
a 256–1392 byte packet size, and a fresh 32-character lowercase hex token.
The destination IP is always the authenticated HTTPS peer's IP; this is a
LAN probe. New Windows clients request `handshake=1`: the host binds its UDP
sender, sends an ungraded 32-byte token warmup, and flushes
`X-PyroWave-Udp-Port` over paired HTTPS while its final XML body remains
pending. The client sends the token from its receiving socket to that port.
The host retries warmups every 100 ms and allows at most 1500 ms for a matching
token from the authenticated HTTPS peer's IP. It uses the observed UDP source
port for the measured return traffic. This establishes outbound UDP state on
both peers without unsolicited inbound allowances. Warmups and handshake time
are excluded from delivery scores. The final XML uses connection-close framing;
handshake failures after the initial headers return XML with `status_code=500`
and a failure message. Missing or zero `handshake` retains the legacy probe.
The host refuses probes during stream activity and serializes them with stream
operations on the existing blocking worker. Each probe lasts two seconds and
paces whole packets in 1 ms groups. Its UDP payload is `packetsize + 48` bytes:
ASCII token at bytes 0–31, big-endian sequence at bytes 32–35, then filler.
Each packet is charged `packetsize + 134` wire bytes, matching the conservative
IPv6/encrypted streaming budget. HTTPS returns XML `expected`, `sent`, and
`elapsedMs`; reliable counts include lost final packets. Duplicates, foreign
packets, and previous probes cannot inflate delivery. Sequence IDs tolerate
reordering; a 100 ms drain still charges tail delay against the send schedule.

Calibration offers four targets: Minimum is half the developer's recommended
image bitrate rounded down to 5 Mbps (at least 5 Mbps), Recommended is the full
image recommendation, Moderate aims for 60% of the slower known link speed (never below
Recommended, lowered to the stable budget when the path cannot carry it),
and Maximum uses the full stable budget. Applied rates include FEC and overhead;
Moderate's 60% includes those costs.

The UDP search starts at the ceiling bounded by known routed endpoint link
speeds and the 3 Gbps UI limit. For Minimum and Recommended, the ceiling also
stops at the largest quality target in the matrix, allowing applied rounding
and the 5% confirmation margin. Failed ceilings are bisected to 5 Mbps. A pass requires at least 98% of planned packets sent
(unsent packets count as lost), under 2% aggregate loss and under 5% in any
100 ms window, finite timing measurements, delay growth at most 2 ms, and sender duration within
2% of the requested duration. These are calibration policy thresholds, not FEC
recovery guarantees. The highest passing rate is reduced by 5% where possible
and measured twice afresh. Failed confirmation reduces the rate by 20% and
retests; persistent loss, blocked UDP, malformed responses, or an unsupported
host do not produce a rate. Cancellation abandons the current result.
The separate strict diagnostic grade retains the 4 ms p99 transit-variation
threshold. It does not gate the usable budget or produce a calibration warning;
result colors reflect whether the selected image-quality target is met.

Each GPU format tests its chosen image target directly within that confirmed
wire budget. A passing ceiling stops the search; no lower successful probes are
needed first. After a failure, the author guide can establish a lower bracket
for bandwidth targets. The existing lower-quality floor probe and 10% GPU-cost
saving check govern recovery below the guide. At most six bitrate bisections
refine the device boundary. Every passing candidate uses the same full timed
measurement as before (at least 300 frames or three seconds of frames, p99),
with the same warmup and system-stall retry. UDP duration, loss/delay thresholds,
5 Mbps search precision and two fresh confirmations are unchanged.
Results show the applied total Mbps, visible reduced/low quality, and image Mbps
in the details. Format measurements use the selected packet size and respect
the sender's frame capacity. Rates round up to 5 Mbps only when they still fit
the confirmed budget.

Moonlight announces `x-ss-video[0].pyrowaveLinkMbps` when the routed client wired
link speed is known. Host packet pacing uses the smaller known host/client link
speed, preventing a faster host from sending oversized groups into a slower
receiver. The host limits the total budget at physical link capacity; it no
longer silently applies a second 20% reduction to an already tested allowance.
Calibration results are not cached or silently reapplied at a later launch.

This tests fresh UDP delivery and synthetic GPU work separately. It does not
prove sustained gameplay smoothness, host encoding speed, frame-burst delivery,
or physical scanout. The older 32 MiB HTTPS download endpoint remains available
for older clients; new calibration does not use its loss-hidden throughput as
proof of stability.

#pragma once
#include <cstdint>
#include <cstring>

namespace oss {

constexpr uint32_t kMagicVideo   = 0x5653534F; // "OSSV"
constexpr uint32_t kMagicControl = 0x4353534F; // "OSSC"
constexpr uint32_t kMagicAudio   = 0x4153534F; // "OSSA"
constexpr uint32_t kMagicBeacon  = 0x4253534F; // "OSSB"
constexpr uint32_t kMagicHolo    = 0x4853534F; // "OSSH"

constexpr uint16_t kDefaultPort       = 19770;
constexpr uint16_t kDiscoveryPort     = 19771;
constexpr size_t   kMaxShardPayload        = 1320; // Safe below 1500 Ethernet MTU
constexpr uint16_t kMaxFecGroupDataShards  = 200;  // Keeps K_g + M_g <= 236 <= 255 & UDP <= 1392B < MTU
constexpr uint16_t kHoloTileSize           = 32;
constexpr uint16_t kHoloMaxCols       = 128;  // Up to 4096 px wide
constexpr uint16_t kHoloMaxRows       = 72;   // Up to 2304 px tall
constexpr size_t   kHoloMaskBytes        = (kHoloMaxCols * kHoloMaxRows + 7) / 8; // 1152 bytes
constexpr size_t   kHoloMaxFragBytes     = 1280; // Ensures UDP packet <= 1400B (0 IP fragmentation)
constexpr uint16_t kHoloMaxAckTilesPerPkt = 600; // <= 1228B UDP datagram (< 1500B MTU)
constexpr uint32_t kAudioSampleRate      = 48000;
constexpr uint16_t kAudioChannels     = 2;
constexpr uint16_t kAudioFrameSamples = 240;  // 5ms per UDP audio packet (960 bytes PCM, 1.536 Mbps lossless)

enum class CodecType : uint8_t {
    H264 = 1,
    HEVC = 2,
};

enum class EncoderPreset : uint8_t {
    Speed    = 0, // CODECAPI_AVEncCommonQualityVsSpeed = 0 (fastest 120fps)
    Balanced = 1, // CODECAPI_AVEncCommonQualityVsSpeed = 50
    Quality  = 2, // CODECAPI_AVEncCommonQualityVsSpeed = 100
};

enum class PacketKind : uint8_t {
    VideoShard        = 1,
    AudioPcm          = 2,
    HoloTileMask      = 3,
    HoloLosslessTile  = 4,
    HoloMoveCopy      = 5,

    ViewerHello       = 10,
    ViewerHeartbeat   = 11,
    RequestKeyframe   = 12,
    TransportFeedback = 13,
    InputEvent        = 14,
    ViewerGoodbye     = 15,
    ClipboardText     = 16,
    ShardNack         = 17, // Selective micro-NACK bitmask for burst loss exceeding RS-FEC parity M
    HoloStateAck      = 18, // Receiver tile state / applied version token ACK

    HostWelcome       = 20,
    LanBeacon         = 30,
};

enum class SuperScreenMode : uint8_t {
    Off        = 0,
    MatchMode  = 1,
    VirtualIdd = 2,
};

#pragma pack(push, 1)

struct ControlHeader {
    uint32_t magic = kMagicControl;
    uint8_t  kind  = 0;
    uint8_t  flags = 0;
    uint16_t seq   = 0;
    uint64_t send_qpc_us = 0;
};

struct ViewerHelloMsg {
    ControlHeader hdr;
    uint32_t requested_width = 3024;
    uint32_t requested_height = 1890;
    uint32_t requested_fps = 120;
    uint32_t requested_bitrate_kbps = 70000; // 70 Mbps sweet spot for 100 Mbps physical LAN
    uint32_t link_ceiling_kbps = 88000;      // Hard wire-rate pacer ceiling (prevents 100M switch bufferbloat)
    uint16_t requested_dpi = 192;            // 200% Retina default for MBP14
    uint8_t  prefer_hevc = 1;
    uint8_t  super_screen_mode = static_cast<uint8_t>(SuperScreenMode::Off);
    uint8_t  enable_audio = 1;
    uint8_t  encoder_preset = static_cast<uint8_t>(EncoderPreset::Balanced);
    uint8_t  enable_holosplit = 0; // Default OFF: unified single-layer artifact-free HEVC stream
};

struct HostWelcomeMsg {
    ControlHeader hdr;
    uint32_t actual_width = 0;
    uint32_t actual_height = 0;
    uint32_t actual_fps = 0;
    uint32_t actual_bitrate_kbps = 0;
    uint8_t  codec = static_cast<uint8_t>(CodecType::HEVC);
    uint8_t  super_screen_active = 0;
    uint8_t  audio_active = 0;
    uint8_t  holosplit_active = 0;
    uint32_t session_id = 0;
};

struct TransportFeedbackMsg {
    ControlHeader hdr;
    uint32_t last_frame_id = 0;
    uint32_t window_received_shards = 0;
    uint32_t window_expected_shards = 0;
    uint32_t window_fec_recovered_frames = 0;
    uint32_t window_incomplete_frames = 0;
    uint32_t arrival_jitter_us = 0;
    uint64_t echoed_host_qpc_us = 0;
};

// Selective Micro-NACK: requests retransmission of up to 8 specific missing data shards in <0.5ms
// Avoids triggering a giant 200KB IDR keyframe on a 100Mbps LAN!
struct ShardNackMsg {
    ControlHeader hdr;
    uint32_t frame_id = 0;
    uint16_t count = 0;
    uint8_t  group_idx = 0;
    uint8_t  reserved = 0;
    uint16_t missing_indices[8]{};
};

enum class InputKind : uint8_t {
    MouseMoveAbs = 1,
    MouseMoveRel = 2,
    MouseButton  = 3,
    MouseWheel   = 4,
    MouseHWheel  = 5,
    KeyScancode  = 6,
};

struct InputEventMsg {
    ControlHeader hdr;
    uint8_t  input_kind = 0;
    uint8_t  button_or_down = 0; // Bit 7 = down, Bit 6 = extended key, Bits 0..2 = mouse button
    uint16_t scancode = 0;       // Windows PS/2 Set-1 scancode
    int32_t  x_or_dx = 0;        // 0..65535 for Abs, delta px for Rel
    int32_t  y_or_dy = 0;
    int32_t  wheel_delta = 0;
};

struct VideoShardHeader {
    uint32_t magic = kMagicVideo;
    uint8_t  kind  = static_cast<uint8_t>(PacketKind::VideoShard);
    uint8_t  codec = static_cast<uint8_t>(CodecType::HEVC);
    uint8_t  is_keyframe = 0;
    uint8_t  fec_suppressed = 0;

    uint32_t frame_id = 0;
    uint16_t shard_index = 0;
    uint16_t data_shards_k = 0;
    uint16_t parity_shards_m = 0;
    uint16_t payload_bytes = 0;
    uint16_t shard_size = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint8_t  group_idx = 0;
    uint8_t  group_count = 1;

    uint32_t total_frame_bytes = 0;
    uint32_t group_offset_bytes = 0;
    uint32_t group_data_bytes = 0;
    uint64_t capture_qpc_us = 0;
    uint64_t encode_done_qpc_us = 0;
    uint64_t send_qpc_us = 0;

    int32_t  cursor_x = -1;
    int32_t  cursor_y = -1;
};

// Zero-latency LAN lossless PCM audio packet (48kHz, 16-bit stereo, 5ms = 960 bytes)
struct AudioPcmHeader {
    uint32_t magic = kMagicAudio;
    uint8_t  kind  = static_cast<uint8_t>(PacketKind::AudioPcm);
    uint8_t  channels = kAudioChannels;
    uint16_t sample_frames = kAudioFrameSamples;
    uint32_t seq = 0;
    uint32_t sample_rate = kAudioSampleRate;
    uint64_t send_qpc_us = 0;
};

// UDP LAN Auto-Discovery Beacon (broadcast every 2s on port 19771)
struct LanBeaconMsg {
    uint32_t magic = kMagicBeacon;
    uint8_t  kind  = static_cast<uint8_t>(PacketKind::LanBeacon);
    uint8_t  allow_superscreen = 0;
    uint16_t stream_port = kDefaultPort;
    uint16_t native_width = 0;
    uint16_t native_height = 0;
    uint16_t native_hz = 60;
    uint16_t reserved = 0;
    char     host_name[48]{};
    char     gpu_name[64]{};
};

// HoloSplit motion/static tile bitmap header (bit=1: moving tile, bit=0: static tile)
struct HoloTileMaskHeader {
    uint32_t magic = kMagicHolo;
    uint8_t  kind  = static_cast<uint8_t>(PacketKind::HoloTileMask);
    uint8_t  reserved = 0;
    uint16_t cols = 0;
    uint16_t rows = 0;
    uint16_t mask_bytes = 0;
    uint32_t frame_id = 0;
    uint32_t session_id = 0;
};

// HoloSplit DXGI Desktop Scroll / Move Rectangle atlas reuse command
struct HoloMoveCopyHeader {
    uint32_t magic = kMagicHolo;
    uint8_t  kind  = static_cast<uint8_t>(PacketKind::HoloMoveCopy);
    uint8_t  reserved = 0;
    uint16_t src_x = 0;
    uint16_t src_y = 0;
    uint16_t dst_x = 0;
    uint16_t dst_y = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint32_t frame_id = 0;
    uint32_t session_id = 0;
};

// HoloSplit 100% bit-exact lossless RGB 4:4:4 tile fragment header
struct HoloLosslessTileHeader {
    uint32_t magic = kMagicHolo;
    uint8_t  kind  = static_cast<uint8_t>(PacketKind::HoloLosslessTile);
    uint8_t  frag_idx = 0;
    uint8_t  frag_count = 1;
    uint8_t  reserved = 0;
    uint32_t frame_id = 0;
    uint32_t session_id = 0;
    uint16_t tile_x = 0;
    uint16_t tile_y = 0;
    uint16_t tile_w = 0;
    uint16_t tile_h = 0;
    uint16_t total_comp_bytes = 0;
    uint16_t frag_payload_bytes = 0;
    uint64_t tile_hash64 = 0;
};

// HoloSplit Receiver -> Host tile acknowledgment chunk (followed by `tile_count` uint16_t version tokens)
struct HoloStateAckHeader {
    ControlHeader hdr;
    uint32_t session_id = 0;
    uint16_t cols = 0;
    uint16_t rows = 0;
    uint16_t start_tile_idx = 0;
    uint16_t tile_count = 0;
};

#pragma pack(pop)

inline uint16_t holo_ver_token16(uint32_t ver) {
    if (ver == 0) return 0;
    return static_cast<uint16_t>((ver % 65535U) + 1U);
}

} // namespace oss

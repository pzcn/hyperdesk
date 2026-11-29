#import "OssMacEngine.h"
#import <VideoToolbox/VideoToolbox.h>
#import <CoreVideo/CoreVideo.h>
#import <AVFoundation/AVFoundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <Carbon/Carbon.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
#include <mach/mach_time.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>
#include <cstring>

#include "../../shared/protocol.hpp"
#include "../../shared/gf256_fec.hpp"
#include "../../shared/fec_assembler.hpp"
#include "../../shared/holosplit_codec.hpp"

@implementation OssDiscoveredHost
@end

@implementation OssStreamStats
@end

namespace {

uint64_t mac_now_us() {
    static mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t info{};
        mach_timebase_info(&info);
        return info;
    }();
    return (mach_absolute_time() * tb.numer) / (tb.denom * 1000ULL);
}

// Inline Metal shader: Matched BT.709 Studio-Range (16..235 Y, 16..240 CbCr) -> Full-Range sRGB
// Unified zero-halo shader (optional lossless tile overlay only when host enables HoloSplit)
static NSString *const kMetalNv12ShaderSource = @R"(
#include <metal_stdlib>
using namespace metal;

struct VertOut {
    float4 pos [[position]];
    float2 uv;
};

vertex VertOut vs_quad(uint vid [[vertex_id]]) {
    constexpr float2 pos[4] = { {-1, -1}, {1, -1}, {-1, 1}, {1, 1} };
    constexpr float2 uv[4]  = { { 0,  1}, {1,  1}, { 0, 0}, {1, 0} };
    VertOut o;
    o.pos = float4(pos[vid], 0.0, 1.0);
    o.uv  = uv[vid];
    return o;
}

fragment float4 fs_nv12(VertOut in [[stage_in]],
                        texture2d<float> texY        [[texture(0)]],
                        texture2d<float> texUV       [[texture(1)]],
                        texture2d<float> texLossless [[texture(2)]],
                        texture2d<uint>  texState    [[texture(3)]],
                        constant uint   &holoActive  [[buffer(0)]]) {
    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);

    if (holoActive != 0u) {
        uint2 pix = uint2(in.uv * float2(texY.get_width(), texY.get_height()));
        uint2 tileCoord = min(pix / 32u, uint2(texState.get_width() - 1u, texState.get_height() - 1u));
        if (texState.read(tileCoord).r == 1u) {
            return texLossless.sample(s, in.uv);
        }
    }

    // ITU-R BT.709 Studio Range (Y: 16..235, CbCr: 16..240) -> Full RGB (0..1)
    float y = (texY.sample(s, in.uv).r - (16.0 / 255.0)) * (255.0 / 219.0);
    float2 cbcr = (texUV.sample(s, in.uv).rg - float2(128.0 / 255.0)) * (255.0 / 224.0);
    float r = y + 1.5748 * cbcr.y;
    float g = y - 0.1873 * cbcr.x - 0.4681 * cbcr.y;
    float b = y + 1.8556 * cbcr.x;
    return float4(saturate(float3(r, g, b)), 1.0);
}
)";

// Map macOS virtual keycodes (Carbon kVK_*) to Windows PS/2 Set-1 Scancodes (+ bit 8 = extended)
uint16_t mac_keycode_to_win_scancode(uint16_t k, bool office_mode) {
    if (office_mode) {
        // Office mode: Mac Command -> Windows Left Ctrl (preserves Cmd+C/V/Z/S muscle memory!)
        if (k == kVK_Command || k == kVK_RightCommand) return 0x1D;
    }
    switch (k) {
        case kVK_ANSI_A: return 0x1E; case kVK_ANSI_B: return 0x30; case kVK_ANSI_C: return 0x2E;
        case kVK_ANSI_D: return 0x20; case kVK_ANSI_E: return 0x12; case kVK_ANSI_F: return 0x21;
        case kVK_ANSI_G: return 0x22; case kVK_ANSI_H: return 0x23; case kVK_ANSI_I: return 0x17;
        case kVK_ANSI_J: return 0x24; case kVK_ANSI_K: return 0x25; case kVK_ANSI_L: return 0x26;
        case kVK_ANSI_M: return 0x32; case kVK_ANSI_N: return 0x31; case kVK_ANSI_O: return 0x18;
        case kVK_ANSI_P: return 0x19; case kVK_ANSI_Q: return 0x10; case kVK_ANSI_R: return 0x13;
        case kVK_ANSI_S: return 0x1F; case kVK_ANSI_T: return 0x14; case kVK_ANSI_U: return 0x16;
        case kVK_ANSI_V: return 0x2F; case kVK_ANSI_W: return 0x11; case kVK_ANSI_X: return 0x2D;
        case kVK_ANSI_Y: return 0x15; case kVK_ANSI_Z: return 0x2C;
        case kVK_ANSI_1: return 0x02; case kVK_ANSI_2: return 0x03; case kVK_ANSI_3: return 0x04;
        case kVK_ANSI_4: return 0x05; case kVK_ANSI_5: return 0x06; case kVK_ANSI_6: return 0x07;
        case kVK_ANSI_7: return 0x08; case kVK_ANSI_8: return 0x09; case kVK_ANSI_9: return 0x0A;
        case kVK_ANSI_0: return 0x0B;
        case kVK_Return: return 0x1C; case kVK_Escape: return 0x01; case kVK_Delete: return 0x0E;
        case kVK_Tab:    return 0x0F; case kVK_Space:  return 0x39;
        case kVK_ANSI_Minus: return 0x0C; case kVK_ANSI_Equal: return 0x0D;
        case kVK_ANSI_LeftBracket: return 0x1A; case kVK_ANSI_RightBracket: return 0x1B;
        case kVK_ANSI_Backslash: return 0x2B; case kVK_ANSI_Semicolon: return 0x27;
        case kVK_ANSI_Quote: return 0x28; case kVK_ANSI_Grave: return 0x29;
        case kVK_ANSI_Comma: return 0x33; case kVK_ANSI_Period: return 0x34; case kVK_ANSI_Slash: return 0x35;
        case kVK_CapsLock: return 0x3A;
        case kVK_F1: return 0x3B; case kVK_F2: return 0x3C; case kVK_F3: return 0x3D; case kVK_F4: return 0x3E;
        case kVK_F5: return 0x3F; case kVK_F6: return 0x40; case kVK_F7: return 0x41; case kVK_F8: return 0x42;
        case kVK_F9: return 0x43; case kVK_F10: return 0x44; case kVK_F11: return 0x57; case kVK_F12: return 0x58;
        case kVK_Shift: return 0x2A; case kVK_RightShift: return 0x36;
        case kVK_Control: return 0x1D; case kVK_RightControl: return 0x11D;
        case kVK_Option: return 0x38; case kVK_RightOption: return 0x138;
        case kVK_Command: return 0x15B; case kVK_RightCommand: return 0x15C; // Win keys in gaming mode
        case kVK_UpArrow: return 0x148; case kVK_DownArrow: return 0x150;
        case kVK_LeftArrow: return 0x14B; case kVK_RightArrow: return 0x14D;
        case kVK_ForwardDelete: return 0x153; case kVK_Home: return 0x147; case kVK_End: return 0x14F;
        case kVK_PageUp: return 0x149; case kVK_PageDown: return 0x151;
        default: return 0;
    }
}

struct NaluSlice {
    const uint8_t *ptr;
    size_t len;
};

std::vector<NaluSlice> split_annexb_nalus(const uint8_t *data, size_t size) {
    std::vector<NaluSlice> out;
    size_t i = 0;
    auto find_start = [&](size_t from, size_t &sc_len) -> size_t {
        for (size_t p = from; p + 3 <= size; ++p) {
            if (data[p] == 0 && data[p + 1] == 0) {
                if (data[p + 2] == 1) { sc_len = 3; return p; }
                if (p + 3 < size && data[p + 2] == 0 && data[p + 3] == 1) { sc_len = 4; return p; }
            }
        }
        sc_len = 0;
        return size;
    };

    size_t sc_len = 0;
    size_t pos = find_start(0, sc_len);
    while (pos < size) {
        size_t nalu_start = pos + sc_len;
        size_t next_sc_len = 0;
        size_t next_pos = find_start(nalu_start, next_sc_len);
        if (next_pos > nalu_start) {
            out.push_back({data + nalu_start, next_pos - nalu_start});
        }
        pos = next_pos;
        sc_len = next_sc_len;
    }
    return out;
}

struct VtTimingSlot {
    double tReasmSec = 0.0;
    uint64_t seq = 0;
};

double mac_percentile(std::vector<double> vals, double q) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    size_t idx = static_cast<size_t>(q * static_cast<double>(vals.size() - 1));
    return vals[std::min(idx, vals.size() - 1)];
}

} // namespace

@interface OssMacClient () <MTKViewDelegate> {
    int _sock;
    int _beaconSock;
    sockaddr_in _hostAddr;
    std::atomic<bool> _running;
    std::atomic<bool> _discovering;
    std::atomic<uint16_t> _ctrlSeq;
    std::thread _recvThread;
    std::thread _beaconThread;

    // VideoToolbox Hardware Decoder
    CMVideoFormatDescriptionRef _fmtDesc;
    VTDecompressionSessionRef _vtSession;
    oss::CodecType _codec;
    std::vector<uint8_t> _vps, _sps, _pps;

    // Zero-Copy Metal Renderer (IOSurface -> CVMetalTextureCache -> CAMetalLayer 120Hz ProMotion)
    __weak MTKView *_mtkView;
    id<MTLDevice> _mtlDevice;
    id<MTLCommandQueue> _cmdQueue;
    id<MTLRenderPipelineState> _pipeline;
    CVMetalTextureCacheRef _texCache;
    std::mutex _frameMutex;
    CVPixelBufferRef _latestPixelBuffer;
    double _latestReasmSec;
    double _latestVtDoneSec;
    uint64_t _latestPresentedSeq;
    std::atomic<bool> _hasFreshFrame;
    std::atomic<bool> _needPli;
    std::atomic<bool> _holoActive;
    VtTimingSlot _vtReasmRing[64];
    uint64_t _frameSeqGen;
    std::mutex _timingMutex;
    std::vector<double> _vtMsSamples;
    std::vector<double> _presentMsSamples;
    std::vector<double> _glassMsSamples;

    // HoloSplit Lossless RGB 4:4:4 Persistent Metal Atlas & Tile State
    oss::HoloSplitReceiver _holoReceiver;
    std::mutex _holoMutex;
    id<MTLTexture> _losslessTex;
    id<MTLTexture> _tileStateTex;
    uint32_t _holoW, _holoH;
    uint32_t _holoSessionId;

    // Zero-latency LAN PCM Audio
    AVAudioEngine *_audioEngine;
    AVAudioPlayerNode *_audioPlayer;
    AVAudioFormat *_audioFormat;
    bool _audioEnabled;
}
@end

@implementation OssMacClient

- (instancetype)init {
    self = [super init];
    if (self) {
        _sock = -1;
        _beaconSock = -1;
        _running = false;
        _discovering = false;
        _ctrlSeq = 1;
        _officeKeymap = YES;
        _encoderPreset = 1; // Default Balanced
        _enableHoloSplit = NO;
        _fmtDesc = nullptr;
        _vtSession = nullptr;
        _texCache = nullptr;
        _latestPixelBuffer = nullptr;
        _latestReasmSec = 0.0;
        _latestVtDoneSec = 0.0;
        _latestPresentedSeq = 0;
        _hasFreshFrame = false;
        _needPli = false;
        _holoActive = false;
        _frameSeqGen = 0;
        _holoW = 0;
        _holoH = 0;
        _holoSessionId = 0;
    }
    return self;
}

- (void)dealloc {
    [self disconnect];
    [self stopLanDiscovery];
}

- (void)emitLog:(NSString *)msg {
    if (self.onLog) {
        dispatch_async(dispatch_get_main_queue(), ^{ self.onLog(msg); });
    }
}

- (void)startLanDiscovery {
    if (_discovering.exchange(true)) return;
    _beaconThread = std::thread([self]() {
        int s = socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0) return;
        int reuse = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));
        timeval tv{0, 250000};
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(oss::kDiscoveryPort);
        addr.sin_addr.s_addr = INADDR_ANY;
        if (bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
            close(s);
            return;
        }
        _beaconSock = s;

        uint8_t buf[512];
        while (_discovering) {
            sockaddr_in from{};
            socklen_t flen = sizeof(from);
            ssize_t n = recvfrom(s, buf, sizeof(buf), 0, reinterpret_cast<sockaddr *>(&from), &flen);
            if (n >= static_cast<ssize_t>(sizeof(oss::LanBeaconMsg))) {
                const auto *b = reinterpret_cast<const oss::LanBeaconMsg *>(buf);
                if (b->magic == oss::kMagicBeacon && b->kind == static_cast<uint8_t>(oss::PacketKind::LanBeacon)) {
                    char ipbuf[INET_ADDRSTRLEN]{};
                    inet_ntop(AF_INET, &from.sin_addr, ipbuf, sizeof(ipbuf));
                    OssDiscoveredHost *h = [OssDiscoveredHost new];
                    h.ip = [NSString stringWithUTF8String:ipbuf];
                    h.port = b->stream_port;
                    h.hostName = [NSString stringWithUTF8String:b->host_name];
                    h.gpuName = [NSString stringWithUTF8String:b->gpu_name];
                    h.nativeWidth = b->native_width;
                    h.nativeHeight = b->native_height;
                    h.nativeHz = b->native_hz;
                    if (self.onHostDiscovered) {
                        dispatch_async(dispatch_get_main_queue(), ^{ self.onHostDiscovered(h); });
                    }
                }
            }
        }
        close(s);
        _beaconSock = -1;
    });
}

- (void)stopLanDiscovery {
    _discovering = false;
    if (_beaconThread.joinable()) _beaconThread.join();
}

- (BOOL)setupMetal:(MTKView *)view {
    _mtkView = view;
    _mtlDevice = view.device ?: MTLCreateSystemDefaultDevice();
    if (!_mtlDevice) return NO;
    view.device = _mtlDevice;
    view.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
    view.preferredFramesPerSecond = 120; // Native CADisplayLink / ProMotion 120Hz tick
    view.enableSetNeedsDisplay = NO;
    view.paused = NO;
    view.delegate = self;

    _cmdQueue = [_mtlDevice newCommandQueue];
    NSError *err = nil;
    id<MTLLibrary> lib = [_mtlDevice newLibraryWithSource:kMetalNv12ShaderSource options:nil error:&err];
    if (!lib) {
        [self emitLog:[NSString stringWithFormat:@"[Metal] Shader error: %@", err.localizedDescription]];
        return NO;
    }

    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs_nv12"];
    pd.colorAttachments[0].pixelFormat = view.colorPixelFormat;
    _pipeline = [_mtlDevice newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!_pipeline) return NO;

    CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, _mtlDevice, nullptr, &_texCache);
    return _texCache != nullptr;
}

- (void)setupAudio {
    _audioEngine = [[AVAudioEngine alloc] init];
    _audioPlayer = [[AVAudioPlayerNode alloc] init];
    _audioFormat = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatInt16
                                                    sampleRate:oss::kAudioSampleRate
                                                      channels:oss::kAudioChannels
                                                   interleaved:YES];
    [_audioEngine attachNode:_audioPlayer];
    [_audioEngine connect:_audioPlayer to:_audioEngine.mainMixerNode format:_audioFormat];
    NSError *err = nil;
    if ([_audioEngine startAndReturnError:&err]) {
        [_audioPlayer play];
        _audioEnabled = true;
    }
}

- (BOOL)connectToHost:(NSString *)ip
                 port:(uint16_t)port
                width:(uint32_t)width
               height:(uint32_t)height
                  fps:(uint32_t)fps
          bitrateMbps:(uint32_t)bitrateMbps
      linkCeilingMbps:(uint32_t)linkCeilingMbps
           preferHevc:(BOOL)preferHevc
      superScreenMode:(uint8_t)superScreenMode
          enableAudio:(BOOL)enableAudio
            metalView:(MTKView *)metalView {
    [self disconnect];
    if (![self setupMetal:metalView]) return NO;
    if (enableAudio) [self setupAudio];

    _sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (_sock < 0) return NO;
    int rcvbuf = 8 * 1024 * 1024;
    setsockopt(_sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    fcntl(_sock, F_SETFL, O_NONBLOCK);

    std::memset(&_hostAddr, 0, sizeof(_hostAddr));
    _hostAddr.sin_family = AF_INET;
    _hostAddr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip.UTF8String, &_hostAddr.sin_addr) != 1) {
        close(_sock);
        _sock = -1;
        return NO;
    }

    oss::ViewerHelloMsg hello{};
    hello.hdr.kind = static_cast<uint8_t>(oss::PacketKind::ViewerHello);
    hello.hdr.seq = _ctrlSeq++;
    hello.hdr.send_qpc_us = mac_now_us();
    hello.requested_width = width;
    hello.requested_height = height;
    hello.requested_fps = fps;
    hello.requested_bitrate_kbps = bitrateMbps * 1000;
    hello.link_ceiling_kbps = linkCeilingMbps * 1000;
    hello.requested_dpi = 192;
    hello.prefer_hevc = preferHevc ? 1 : 0;
    hello.super_screen_mode = superScreenMode;
    hello.enable_audio = enableAudio ? 1 : 0;
    hello.encoder_preset = _encoderPreset;
    hello.enable_holosplit = _enableHoloSplit ? 1 : 0;

    for (int i = 0; i < 3; ++i) {
        sendto(_sock, &hello, sizeof(hello), 0, reinterpret_cast<sockaddr *>(&_hostAddr), sizeof(_hostAddr));
    }

    _codec = preferHevc ? oss::CodecType::HEVC : oss::CodecType::H264;
    _latestPresentedSeq = 0;
    _hasFreshFrame = false;
    _needPli = false;
    _holoActive = false;
    [self configureHoloTexturesWidth:4 height:4 sessionId:0];
    _running = true;

    _recvThread = std::thread([self, hello]() { [self receiveLoopWithHello:hello]; });
    return YES;
}

- (void)configureHoloTexturesWidth:(uint32_t)w height:(uint32_t)h sessionId:(uint32_t)sessionId {
    if (w == 0 || h == 0 || !_mtlDevice) return;
    std::lock_guard<std::mutex> lk(_holoMutex);
    if (sessionId != 0 && _holoSessionId == sessionId && _holoW == w && _holoH == h &&
        _losslessTex && _tileStateTex) {
        return;
    }
    _holoW = w;
    _holoH = h;
    _holoSessionId = sessionId;

    MTLTextureDescriptor *ld = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:w height:h mipmapped:NO];
    ld.usage = MTLTextureUsageShaderRead;
    _losslessTex = [_mtlDevice newTextureWithDescriptor:ld];
    {
        std::vector<uint8_t> emptyBgra(static_cast<size_t>(w) * h * 4, 0);
        [_losslessTex replaceRegion:MTLRegionMake2D(0, 0, w, h)
                         mipmapLevel:0
                           withBytes:emptyBgra.data()
                         bytesPerRow:static_cast<NSUInteger>(w) * 4];
    }

    uint16_t cols = static_cast<uint16_t>((w + oss::kHoloTileSize - 1) / oss::kHoloTileSize);
    uint16_t rows = static_cast<uint16_t>((h + oss::kHoloTileSize - 1) / oss::kHoloTileSize);
    MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Uint
                                                                                  width:cols height:rows mipmapped:NO];
    sd.usage = MTLTextureUsageShaderRead;
    _tileStateTex = [_mtlDevice newTextureWithDescriptor:sd];
    std::vector<uint8_t> zeros(static_cast<size_t>(cols) * rows, 0);
    [_tileStateTex replaceRegion:MTLRegionMake2D(0, 0, cols, rows) mipmapLevel:0 withBytes:zeros.data() bytesPerRow:cols];

    __weak OssMacClient *weakSelf = self;
    _holoReceiver.configure(w, h, sessionId,
        [weakSelf](uint32_t px, uint32_t py, uint32_t pw, uint32_t ph, const uint8_t *bgra, size_t stride) {
            OssMacClient *strong = weakSelf;
            if (!strong || !strong->_losslessTex || pw == 0 || ph == 0) return;
            MTLRegion reg = MTLRegionMake2D(static_cast<NSUInteger>(px), static_cast<NSUInteger>(py), pw, ph);
            [strong->_losslessTex replaceRegion:reg mipmapLevel:0 withBytes:bgra bytesPerRow:stride];
        },
        [weakSelf](uint16_t cols, uint16_t rows, const uint8_t *state) {
            OssMacClient *strong = weakSelf;
            if (!strong || !strong->_tileStateTex) return;
            [strong->_tileStateTex replaceRegion:MTLRegionMake2D(0, 0, cols, rows) mipmapLevel:0 withBytes:state bytesPerRow:cols];
            MTKView *v = strong->_mtkView;
            if (v) {
                dispatch_async(dispatch_get_main_queue(), ^{ [v setNeedsDisplay:YES]; });
            }
        });
}

- (void)ensureVtDecoderReady {
    if (_vtSession) return;
    OSStatus st = noErr;
    if (_codec == oss::CodecType::HEVC) {
        if (_vps.empty() || _sps.empty() || _pps.empty()) return;
        const uint8_t *ptrs[3] = { _vps.data(), _sps.data(), _pps.data() };
        const size_t sizes[3]  = { _vps.size(), _sps.size(), _pps.size() };
        st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, 3, ptrs, sizes, 4, nullptr, &_fmtDesc);
    } else {
        if (_sps.empty() || _pps.empty()) return;
        const uint8_t *ptrs[2] = { _sps.data(), _pps.data() };
        const size_t sizes[2]  = { _sps.size(), _pps.size() };
        st = CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, 2, ptrs, sizes, 4, &_fmtDesc);
    }
    if (st != noErr || !_fmtDesc) return;

    NSDictionary *spec = @{
        (id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @YES
    };
    NSDictionary *dstAttrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferMetalCompatibilityKey: @YES,
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };

    VTDecompressionOutputCallbackRecord cb{};
    cb.decompressionOutputCallback = [](void *refcon, void *sourceFrameRefCon, OSStatus status, VTDecodeInfoFlags,
                                        CVImageBufferRef imgBuf, CMTime, CMTime) {
        if (status != noErr || !imgBuf) return;
        double tVtDone = CACurrentMediaTime();
        OssMacClient *client = (__bridge OssMacClient *)refcon;
        uintptr_t tag = reinterpret_cast<uintptr_t>(sourceFrameRefCon);
        VtTimingSlot slotMeta = (tag >= 1 && tag <= 64) ? client->_vtReasmRing[tag - 1] : VtTimingSlot{tVtDone, 0};
        {
            std::lock_guard<std::mutex> lk(client->_frameMutex);
            if (slotMeta.seq != 0 && slotMeta.seq <= client->_latestPresentedSeq) {
                return; // Monotonic display order guard: never regress to older decoded frame!
            }
            if (slotMeta.seq != 0) client->_latestPresentedSeq = slotMeta.seq;
            if (client->_latestPixelBuffer) CFRelease(client->_latestPixelBuffer);
            client->_latestPixelBuffer = (CVPixelBufferRef)CFRetain(imgBuf);
            client->_latestReasmSec = slotMeta.tReasmSec;
            client->_latestVtDoneSec = tVtDone;
        }
        client->_hasFreshFrame.store(true, std::memory_order_release);
    };
    cb.decompressionOutputRefCon = (__bridge void *)self;

    st = VTDecompressionSessionCreate(kCFAllocatorDefault, _fmtDesc, (__bridge CFDictionaryRef)spec,
                                      (__bridge CFDictionaryRef)dstAttrs, &cb, &_vtSession);
    if (st == noErr) {
        VTSessionSetProperty(_vtSession, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
        [self emitLog:@"[VideoToolbox] Apple Silicon 零拷贝硬解已就绪 (BT.709 VideoRange -> Metal 120Hz)"];
    }
}

- (double)decodeAnnexBFrame:(const uint8_t *)data size:(size_t)size frameRefTag:(uintptr_t)refTag frameSeq:(uint64_t)seq {
    uint64_t t0 = mac_now_us();
    auto nalus = split_annexb_nalus(data, size);
    std::vector<uint8_t> hvcc_buf;
    hvcc_buf.reserve(size + 64);

    bool param_changed = false;
    for (const auto &n : nalus) {
        if (n.len == 0) continue;
        if (_codec == oss::CodecType::HEVC) {
            uint8_t ntype = (n.ptr[0] >> 1) & 0x3F;
            if (ntype == 32) { _vps.assign(n.ptr, n.ptr + n.len); param_changed = true; continue; }
            if (ntype == 33) { _sps.assign(n.ptr, n.ptr + n.len); param_changed = true; continue; }
            if (ntype == 34) { _pps.assign(n.ptr, n.ptr + n.len); param_changed = true; continue; }
        } else {
            uint8_t ntype = n.ptr[0] & 0x1F;
            if (ntype == 7) { _sps.assign(n.ptr, n.ptr + n.len); param_changed = true; continue; }
            if (ntype == 8) { _pps.assign(n.ptr, n.ptr + n.len); param_changed = true; continue; }
        }
        uint32_t be_len = htonl(static_cast<uint32_t>(n.len));
        size_t old = hvcc_buf.size();
        hvcc_buf.resize(old + 4 + n.len);
        std::memcpy(hvcc_buf.data() + old, &be_len, 4);
        std::memcpy(hvcc_buf.data() + old + 4, n.ptr, n.len);
    }

    if (param_changed && !_vtSession) {
        [self ensureVtDecoderReady];
    }
    if (!_vtSession || hvcc_buf.empty()) return 0.0;

    CMBlockBufferRef blockBuf = nullptr;
    if (CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, hvcc_buf.size(),
                                           kCFAllocatorDefault, nullptr, 0, hvcc_buf.size(), 0, &blockBuf) != noErr) {
        return 0.0;
    }
    CMBlockBufferReplaceDataBytes(hvcc_buf.data(), blockBuf, 0, hvcc_buf.size());

    CMSampleBufferRef sampleBuf = nullptr;
    const size_t sampleSize = hvcc_buf.size();
    CMSampleTimingInfo timing{ CMTimeMake(1, 120), CMTimeMake(static_cast<int64_t>(seq), 120), kCMTimeInvalid };
    if (CMSampleBufferCreateReady(kCFAllocatorDefault, blockBuf, _fmtDesc, 1, 1, &timing, 1, &sampleSize, &sampleBuf) == noErr) {
        VTDecodeInfoFlags outFlags = 0;
        OSStatus decSt = VTDecompressionSessionDecodeFrame(
            _vtSession, sampleBuf, 0, reinterpret_cast<void *>(refTag), &outFlags);
        if (decSt != noErr) {
            VTDecompressionSessionInvalidate(_vtSession);
            CFRelease(_vtSession);
            _vtSession = nullptr;
            _needPli = true;
        }
        CFRelease(sampleBuf);
    }
    CFRelease(blockBuf);
    return (mac_now_us() - t0) / 1000.0;
}

- (void)receiveLoopWithHello:(oss::ViewerHelloMsg)hello {
    oss::VideoFrameAssembler assembler;
    std::vector<uint8_t> pkt(16384);
    bool gotWelcome = false;
    uint64_t lastHelloUs = mac_now_us();
    uint64_t lastHoloAckUs = lastHelloUs;
    uint64_t lastFbUs = lastHelloUs;
    uint64_t lastStatUs = lastHelloUs;
    uint32_t statFrames = 0;
    uint64_t statBytes = 0;
    double statDecMs = 0.0;
    uint32_t curW = hello.requested_width, curH = hello.requested_height;

    while (_running) {
        bool any = false;
        for (int burst = 0; burst < 2048; ++burst) {
            ssize_t n = recvfrom(_sock, pkt.data(), pkt.size(), 0, nullptr, nullptr);
            if (n <= 0) break;
            any = true;
            uint32_t magic = *reinterpret_cast<const uint32_t *>(pkt.data());

            if (magic == oss::kMagicControl && n >= static_cast<ssize_t>(sizeof(oss::HostWelcomeMsg))) {
                const auto *w = reinterpret_cast<const oss::HostWelcomeMsg *>(pkt.data());
                if (w->hdr.kind == static_cast<uint8_t>(oss::PacketKind::HostWelcome)) {
                    gotWelcome = true;
                    _codec = static_cast<oss::CodecType>(w->codec);
                    _holoActive = (w->holosplit_active != 0);
                    curW = w->actual_width;
                    curH = w->actual_height;
                    if (_holoActive) {
                        [self configureHoloTexturesWidth:curW height:curH sessionId:w->session_id];
                    }
                    [self emitLog:[NSString stringWithFormat:@"[MacClient] 已连接被控端: %ux%u @ %uHz (%s, SuperScreen=%u, HoloSplit=%s)",
                                   w->actual_width, w->actual_height, w->actual_fps,
                                   _codec == oss::CodecType::HEVC ? "HEVC" : "H.264", w->super_screen_active,
                                   _holoActive ? "ON" : "OFF (纯净低延迟直出)"]];
                }
            } else if (magic == oss::kMagicHolo && _holoActive) {
                std::lock_guard<std::mutex> lk(_holoMutex);
                _holoReceiver.handle_packet(pkt.data(), static_cast<size_t>(n));
            } else if (magic == oss::kMagicAudio && _audioEnabled && n >= static_cast<ssize_t>(sizeof(oss::AudioPcmHeader))) {
                const auto *ah = reinterpret_cast<const oss::AudioPcmHeader *>(pkt.data());
                size_t pcmBytes = static_cast<size_t>(ah->sample_frames) * ah->channels * 2;
                if (static_cast<size_t>(n) >= sizeof(oss::AudioPcmHeader) + pcmBytes) {
                    AVAudioPCMBuffer *abuf = [[AVAudioPCMBuffer alloc] initWithPCMFormat:_audioFormat frameCapacity:ah->sample_frames];
                    abuf.frameLength = ah->sample_frames;
                    std::memcpy(abuf.int16ChannelData[0], pkt.data() + sizeof(oss::AudioPcmHeader), pcmBytes);
                    [_audioPlayer scheduleBuffer:abuf completionHandler:nil];
                }
            } else if (magic == oss::kMagicVideo) {
                auto decodeFrame = [&](const oss::ReassembledVideoFrame &f) {
                    curW = f.width;
                    curH = f.height;
                    uint64_t seq = ++_frameSeqGen;
                    size_t rslot = seq & 63ULL;
                    _vtReasmRing[rslot] = { CACurrentMediaTime(), seq };
                    double dms = [self decodeAnnexBFrame:f.bitstream.data()
                                                    size:f.bitstream.size()
                                             frameRefTag:static_cast<uintptr_t>(rslot + 1)
                                                frameSeq:seq];
                    ++statFrames;
                    statBytes += f.bitstream.size();
                    statDecMs += dms;
                };
                oss::ReassembledVideoFrame frame;
                if (assembler.push_shard(pkt.data(), static_cast<size_t>(n), mac_now_us(), frame)) {
                    decodeFrame(frame);
                    oss::ReassembledVideoFrame extra;
                    while (assembler.pop_ready_frame(mac_now_us(), extra)) {
                        decodeFrame(extra);
                    }
                }
            }
        }

        uint64_t now = mac_now_us();
        {
            oss::ReassembledVideoFrame timedOutExtra;
            while (assembler.pop_ready_frame(now, timedOutExtra)) {
                curW = timedOutExtra.width;
                curH = timedOutExtra.height;
                uint64_t seq = ++_frameSeqGen;
                size_t rslot = seq & 63ULL;
                _vtReasmRing[rslot] = { CACurrentMediaTime(), seq };
                double dms = [self decodeAnnexBFrame:timedOutExtra.bitstream.data()
                                                size:timedOutExtra.bitstream.size()
                                         frameRefTag:static_cast<uintptr_t>(rslot + 1)
                                            frameSeq:seq];
                ++statFrames;
                statBytes += timedOutExtra.bitstream.size();
                statDecMs += dms;
            }
        }
        if (!gotWelcome && now - lastHelloUs > 400000ULL) {
            sendto(_sock, &hello, sizeof(hello), 0, reinterpret_cast<sockaddr *>(&_hostAddr), sizeof(_hostAddr));
            lastHelloUs = now;
        }
        oss::ShardNackMsg nack{};
        if (assembler.consume_pending_nack(nack)) {
            nack.hdr.seq = _ctrlSeq++;
            nack.hdr.send_qpc_us = now;
            sendto(_sock, &nack, sizeof(nack), 0, reinterpret_cast<sockaddr *>(&_hostAddr), sizeof(_hostAddr));
        }
        if (assembler.consume_pli_needed() || _needPli.exchange(false)) {
            oss::ControlHeader pli{};
            pli.kind = static_cast<uint8_t>(oss::PacketKind::RequestKeyframe);
            pli.seq = _ctrlSeq++;
            pli.send_qpc_us = now;
            sendto(_sock, &pli, sizeof(pli), 0, reinterpret_cast<sockaddr *>(&_hostAddr), sizeof(_hostAddr));
        }
        if (_holoActive && (now - lastHoloAckUs >= 40000ULL)) {
            std::vector<std::vector<uint8_t>> ackPkts;
            {
                std::lock_guard<std::mutex> lk(_holoMutex);
                _holoReceiver.build_state_acks([self]() { return _ctrlSeq++; }, now, ackPkts);
            }
            for (const auto &apkt : ackPkts) {
                sendto(_sock, apkt.data(), apkt.size(), 0, reinterpret_cast<sockaddr *>(&_hostAddr), sizeof(_hostAddr));
            }
            lastHoloAckUs = now;
        }
        if (now - lastFbUs >= 100000ULL) {
            auto fb = assembler.build_and_reset_feedback(_ctrlSeq++, now);
            sendto(_sock, &fb, sizeof(fb), 0, reinterpret_cast<sockaddr *>(&_hostAddr), sizeof(_hostAddr));
            lastFbUs = now;
        }
        if (now - lastStatUs >= 1000000ULL) {
            double sec = (now - lastStatUs) / 1e6;
            OssStreamStats *st = [OssStreamStats new];
            st.width = curW;
            st.height = curH;
            st.fps = statFrames / sec;
            st.mbps = (statBytes * 8.0) / (sec * 1e6);
            st.decodeMs = statFrames ? (statDecMs / statFrames) : 0.0;
            st.jitterMs = assembler.jitter_ms();
            st.fecRecovered = assembler.total_fec_recovered();
            {
                std::lock_guard<std::mutex> lk(_holoMutex);
                st.losslessCoveragePct = _holoReceiver.lossless_coverage_pct();
            }
            {
                std::lock_guard<std::mutex> tlk(_timingMutex);
                st.vtCallbackMs = mac_percentile(_vtMsSamples, 0.50);
                st.metalPresentMs = mac_percentile(_presentMsSamples, 0.50);
                st.recvToGlassMs = mac_percentile(_glassMsSamples, 0.50);
                st.recvToGlassP95Ms = mac_percentile(_glassMsSamples, 0.95);
                if (!_glassMsSamples.empty()) {
                    [self emitLog:[NSString stringWithFormat:@"[MacTiming] VT=%.2fms | Present=%.2fms | Recv->Glass P50=%.2fms / P95=%.2fms",
                                   st.vtCallbackMs, st.metalPresentMs, st.recvToGlassMs, st.recvToGlassP95Ms]];
                }
            }
            st.codecName = (_codec == oss::CodecType::HEVC) ? @"HEVC" : @"H.264";
            if (self.onStatsUpdate) {
                dispatch_async(dispatch_get_main_queue(), ^{ self.onStatsUpdate(st); });
            }
            lastStatUs = now;
            statFrames = 0;
            statBytes = 0;
            statDecMs = 0.0;
        }
        if (!any) usleep(250);
    }
}

#pragma mark - MTKViewDelegate (120Hz ProMotion Zero-Copy Present)

- (void)mtkView:(MTKView *)view drawableSizeWillChange:(CGSize)size {}

- (void)drawInMTKView:(MTKView *)view {
    if (!_running || !_hasFreshFrame.exchange(false, std::memory_order_acq_rel)) return;
    CVPixelBufferRef pb = nullptr;
    double tReasm = 0.0, tVtDone = 0.0;
    {
        std::lock_guard<std::mutex> lk(_frameMutex);
        if (_latestPixelBuffer) pb = (CVPixelBufferRef)CFRetain(_latestPixelBuffer);
        tReasm = _latestReasmSec;
        tVtDone = _latestVtDoneSec;
    }
    if (!pb || !_texCache) {
        if (pb) CFRelease(pb);
        return;
    }

    size_t wY = CVPixelBufferGetWidthOfPlane(pb, 0);
    size_t hY = CVPixelBufferGetHeightOfPlane(pb, 0);
    size_t wUV = CVPixelBufferGetWidthOfPlane(pb, 1);
    size_t hUV = CVPixelBufferGetHeightOfPlane(pb, 1);

    CVMetalTextureRef cvTexY = nullptr, cvTexUV = nullptr;
    CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _texCache, pb, nullptr, MTLPixelFormatR8Unorm, wY, hY, 0, &cvTexY);
    CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _texCache, pb, nullptr, MTLPixelFormatRG8Unorm, wUV, hUV, 1, &cvTexUV);

    if (cvTexY && cvTexUV) {
        id<CAMetalDrawable> drawable = view.currentDrawable;
        MTLRenderPassDescriptor *rpd = view.currentRenderPassDescriptor;
        if (drawable && rpd) {
            id<MTLCommandBuffer> cmd = [_cmdQueue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:_pipeline];
            [enc setFragmentTexture:CVMetalTextureGetTexture(cvTexY) atIndex:0];
            [enc setFragmentTexture:CVMetalTextureGetTexture(cvTexUV) atIndex:1];
            uint32_t holoFlag = _holoActive.load(std::memory_order_relaxed) ? 1u : 0u;
            [enc setFragmentBytes:&holoFlag length:sizeof(holoFlag) atIndex:0];
            {
                std::lock_guard<std::mutex> lk(_holoMutex);
                [enc setFragmentTexture:_losslessTex atIndex:2];
                [enc setFragmentTexture:_tileStateTex atIndex:3];
            }
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [enc endEncoding];
            if (tReasm > 0.0 && tVtDone >= tReasm) {
                __weak OssMacClient *weakSelf = self;
                double vtMs = (tVtDone - tReasm) * 1000.0;
                [drawable addPresentedHandler:^(id<MTLDrawable> _Nonnull d) {
                    OssMacClient *strong = weakSelf;
                    if (!strong) return;
                    double tPres = (d.presentedTime > 0.0) ? d.presentedTime : CACurrentMediaTime();
                    double presMs = std::max(0.0, (tPres - tVtDone) * 1000.0);
                    double glassMs = std::max(0.0, (tPres - tReasm) * 1000.0);
                    std::lock_guard<std::mutex> tlk(strong->_timingMutex);
                    strong->_vtMsSamples.push_back(vtMs);
                    strong->_presentMsSamples.push_back(presMs);
                    strong->_glassMsSamples.push_back(glassMs);
                    if (strong->_vtMsSamples.size() > 240) {
                        strong->_vtMsSamples.erase(strong->_vtMsSamples.begin());
                        strong->_presentMsSamples.erase(strong->_presentMsSamples.begin());
                        strong->_glassMsSamples.erase(strong->_glassMsSamples.begin());
                    }
                }];
            }
            [cmd presentDrawable:drawable];
            [cmd commit];
        }
    }
    if (cvTexY) CFRelease(cvTexY);
    if (cvTexUV) CFRelease(cvTexUV);
    CFRelease(pb);
}

#pragma mark - Input Forwarding

- (void)sendInput:(oss::InputEventMsg)ev copies:(int)copies {
    if (_sock < 0 || !_running) return;
    ev.hdr.kind = static_cast<uint8_t>(oss::PacketKind::InputEvent);
    ev.hdr.seq = _ctrlSeq++;
    ev.hdr.send_qpc_us = mac_now_us();
    for (int i = 0; i < copies; ++i) {
        sendto(_sock, &ev, sizeof(ev), 0, reinterpret_cast<sockaddr *>(&_hostAddr), sizeof(_hostAddr));
    }
}

- (void)sendMouseAbsNormX:(double)nx normY:(double)ny {
    oss::InputEventMsg ev{};
    ev.input_kind = static_cast<uint8_t>(oss::InputKind::MouseMoveAbs);
    ev.x_or_dx = std::clamp(static_cast<int32_t>(nx * 65535.0), 0, 65535);
    ev.y_or_dy = std::clamp(static_cast<int32_t>(ny * 65535.0), 0, 65535);
    [self sendInput:ev copies:1];
}

- (void)sendMouseRelDX:(int32_t)dx dy:(int32_t)dy {
    oss::InputEventMsg ev{};
    ev.input_kind = static_cast<uint8_t>(oss::InputKind::MouseMoveRel);
    ev.x_or_dx = dx;
    ev.y_or_dy = dy;
    [self sendInput:ev copies:1];
}

- (void)sendMouseButton:(uint8_t)button down:(BOOL)down {
    oss::InputEventMsg ev{};
    ev.input_kind = static_cast<uint8_t>(oss::InputKind::MouseButton);
    ev.button_or_down = (down ? 0x80 : 0x00) | (button & 0x7F);
    [self sendInput:ev copies:2];
}

- (void)sendMouseWheelDeltaY:(int32_t)dy deltaX:(int32_t)dx {
    if (dy != 0) {
        oss::InputEventMsg ev{};
        ev.input_kind = static_cast<uint8_t>(oss::InputKind::MouseWheel);
        ev.wheel_delta = dy;
        [self sendInput:ev copies:1];
    }
    if (dx != 0) {
        oss::InputEventMsg ev{};
        ev.input_kind = static_cast<uint8_t>(oss::InputKind::MouseHWheel);
        ev.wheel_delta = dx;
        [self sendInput:ev copies:1];
    }
}

- (void)sendMacKeyCode:(uint16_t)macKeyCode down:(BOOL)down {
    uint16_t sc = mac_keycode_to_win_scancode(macKeyCode, _officeKeymap);
    if (sc == 0) return;
    oss::InputEventMsg ev{};
    ev.input_kind = static_cast<uint8_t>(oss::InputKind::KeyScancode);
    ev.scancode = sc & 0xFF;
    ev.button_or_down = (down ? 0x80 : 0x00) | ((sc & 0x100) ? 0x40 : 0x00);
    [self sendInput:ev copies:2];
}

- (void)disconnect {
    if (_running.exchange(false)) {
        if (_sock >= 0) {
            oss::ControlHeader bye{};
            bye.kind = static_cast<uint8_t>(oss::PacketKind::ViewerGoodbye);
            bye.seq = _ctrlSeq++;
            bye.send_qpc_us = mac_now_us();
            sendto(_sock, &bye, sizeof(bye), 0, reinterpret_cast<sockaddr *>(&_hostAddr), sizeof(_hostAddr));
        }
        if (_recvThread.joinable()) _recvThread.join();
    }
    if (_sock >= 0) { close(_sock); _sock = -1; }
    if (_audioEngine) { [_audioPlayer stop]; [_audioEngine stop]; _audioEngine = nil; _audioEnabled = false; }
    if (_vtSession) { VTDecompressionSessionInvalidate(_vtSession); CFRelease(_vtSession); _vtSession = nullptr; }
    if (_fmtDesc) { CFRelease(_fmtDesc); _fmtDesc = nullptr; }
    _vps.clear(); _sps.clear(); _pps.clear();
    if (_texCache) { CFRelease(_texCache); _texCache = nullptr; }
    MTKView *v = _mtkView;
    if (v) {
        dispatch_async(dispatch_get_main_queue(), ^{ v.paused = YES; });
    }
    _holoActive = false;
    _hasFreshFrame = false;
    {
        std::lock_guard<std::mutex> hlk(_holoMutex);
        _holoReceiver.reset();
        _losslessTex = nil;
        _tileStateTex = nil;
        _holoW = 0;
        _holoH = 0;
        _holoSessionId = 0;
    }
    std::lock_guard<std::mutex> lk(_frameMutex);
    if (_latestPixelBuffer) { CFRelease(_latestPixelBuffer); _latestPixelBuffer = nullptr; }
}

@end

#pragma once
#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#import <MetalKit/MetalKit.h>

NS_ASSUME_NONNULL_BEGIN

@interface OssDiscoveredHost : NSObject
@property (nonatomic, copy) NSString *ip;
@property (nonatomic, assign) uint16_t port;
@property (nonatomic, copy) NSString *hostName;
@property (nonatomic, copy) NSString *gpuName;
@property (nonatomic, assign) uint16_t nativeWidth;
@property (nonatomic, assign) uint16_t nativeHeight;
@property (nonatomic, assign) uint16_t nativeHz;
@end

@interface OssStreamStats : NSObject
@property (nonatomic, assign) uint32_t width;
@property (nonatomic, assign) uint32_t height;
@property (nonatomic, assign) double fps;
@property (nonatomic, assign) double mbps;
@property (nonatomic, assign) double decodeMs;
@property (nonatomic, assign) double jitterMs;
@property (nonatomic, assign) uint64_t fecRecovered;
@property (nonatomic, assign) double losslessCoveragePct;
@property (nonatomic, assign) double vtCallbackMs;
@property (nonatomic, assign) double metalPresentMs;
@property (nonatomic, assign) double recvToGlassMs;
@property (nonatomic, assign) double recvToGlassP95Ms;
@property (nonatomic, copy) NSString *codecName;
@end

@interface OssMacClient : NSObject

@property (nonatomic, copy, nullable) void (^onStatsUpdate)(OssStreamStats *stats);
@property (nonatomic, copy, nullable) void (^onHostDiscovered)(OssDiscoveredHost *host);
@property (nonatomic, copy, nullable) void (^onLog)(NSString *line);
@property (nonatomic, assign) BOOL officeKeymap; // YES: Mac Cmd -> Win Ctrl; NO: Raw Gaming Scancode
@property (nonatomic, assign) uint8_t encoderPreset; // 0: Speed, 1: Balanced (default), 2: Quality
@property (nonatomic, assign) BOOL enableHoloSplit; // NO: artifact-free unified HEVC (default); YES: experimental tile overlay

- (void)startLanDiscovery;
- (void)stopLanDiscovery;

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
            metalView:(MTKView *)metalView;

- (void)disconnect;

// Input forwarding hooks (called from NSView / MTKView)
- (void)sendMouseAbsNormX:(double)nx normY:(double)ny;
- (void)sendMouseRelDX:(int32_t)dx dy:(int32_t)dy;
- (void)sendMouseButton:(uint8_t)button down:(BOOL)down;
- (void)sendMouseWheelDeltaY:(int32_t)dy deltaX:(int32_t)dx;
- (void)sendMacKeyCode:(uint16_t)macKeyCode down:(BOOL)down;

@end

NS_ASSUME_NONNULL_END

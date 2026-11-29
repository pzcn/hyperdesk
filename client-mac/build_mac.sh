#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="$SCRIPT_DIR/build"
APP_BUNDLE="$BUILD_DIR/OpenSuperScreen.app"
mkdir -p "$APP_BUNDLE/Contents/MacOS"

echo "[1/3] Compiling Objective-C++ VideoToolbox + Metal + ARM NEON RS-FEC engine..."
clang++ -std=c++20 -O3 -fobjc-arc -fmodules \
    -I"$SCRIPT_DIR/../shared" \
    -c "$SCRIPT_DIR/Sources/OssMacEngine.mm" \
    -o "$BUILD_DIR/OssMacEngine.o"

echo "[2/3] Compiling SwiftUI app + linking Apple Silicon frameworks..."
swiftc -O -parse-as-library \
    -import-objc-header "$SCRIPT_DIR/Sources/OssMacEngine.h" \
    "$SCRIPT_DIR/Sources/OssMacApp.swift" \
    "$BUILD_DIR/OssMacEngine.o" \
    -lc++ \
    -framework SwiftUI -framework AppKit -framework Metal -framework MetalKit \
    -framework VideoToolbox -framework CoreMedia -framework CoreVideo \
    -framework AVFoundation -framework Carbon -framework QuartzCore \
    -o "$APP_BUNDLE/Contents/MacOS/OpenSuperScreen"

echo "[3/3] Writing Info.plist..."
cat > "$APP_BUNDLE/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleExecutable</key><string>OpenSuperScreen</string>
    <key>CFBundleIdentifier</key><string>dev.opensuperscreen.mac</string>
    <key>CFBundleName</key><string>OpenSuperScreen</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>1.0</string>
    <key>NSHighResolutionCapable</key><true/>
    <key>NSLocalNetworkUsageDescription</key><string>用于自动发现并连接局域网内的 Windows 被控端。</string>
</dict>
</plist>
EOF

echo "Build complete! Launch with:"
echo "  open \"$APP_BUNDLE\""

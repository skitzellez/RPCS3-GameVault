#!/bin/sh
# Cross-build Mesa's Dozen Vulkan driver (vulkan_dzn.dll) for the UWP port.
# Usage: build-mesa-dzn.sh <mesa source (tested: 26.2.5)> <build dir>
# Run after the RPCS3 CMake configure step, which creates uwp-implibs (see meson-cross-uwp.ini).
set -e
tc=$(dirname "$(realpath "$0")")
# Port patch (also adds dzn_trace.c to meson.build): expose VK_EXT_shader_uniform_buffer_unsized_array (RPCS3 shader interpreter needs it).
git -C "$1" apply --check "$tc/mesa-dzn-uwp.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-uwp.patch"
# Sampled depth images (D16/D32 + SAMPLED) as typeless resources when D3D12 has no castable-format list (Xbox).
git -C "$1" apply --check "$tc/mesa-dzn-depth-typeless.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-depth-typeless.patch"
# Reuse command buffers' internal D3D12 buffers through a device pool (DZN_NO_BUFPOOL turns it off).
git -C "$1" apply --check "$tc/mesa-dzn-bufpool.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-bufpool.patch"
# Keep D3D12 PSOs across runs in an ID3D12PipelineLibrary file named by DZN_PSO_LIBRARY (RPCS3 sets it per game).
git -C "$1" apply --check "$tc/mesa-dzn-psolib.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-psolib.patch"
# Skip empty image-to-image copies (zero-sized boxes break the D3D12 command list on the Xbox).
git -C "$1" apply --check "$tc/mesa-dzn-empty-copy.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-empty-copy.patch"
# Clip image-to-image copies to the images (RPCS3 overshoots after a resolution scale change; D3D12 on the Xbox then fails Close()).
git -C "$1" apply --check "$tc/mesa-dzn-copy-clamp.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-copy-clamp.patch"
# Log why binding an image failed (HRESULT, device-removed reason, image size): GitHub #9 "GPU lost" after minutes.
git -C "$1" apply --check "$tc/mesa-dzn-bindlog.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-bindlog.patch"
# Log which view or submission made the runtime remove the device (dzn_lost_check in mesa-dzn_trace.c): players' logs only had the later failures.
git -C "$1" apply --check "$tc/mesa-dzn-lostlog.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-lostlog.patch"
# A list whose Close failed is sent empty: submitting it would remove the device.
git -C "$1" apply --check "$tc/mesa-dzn-badlist.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-badlist.patch"
# DZN_NO_SHADER_OPT: shaders marked "do not optimize" (shorter compiles in the Xbox driver).
git -C "$1" apply --check "$tc/mesa-dzn-noopt.patch" 2>/dev/null && git -C "$1" apply "$tc/mesa-dzn-noopt.patch"
# D3D12 command-list call tracer (logs the last calls when a command list fails to close).
cp "$tc/mesa-dzn_trace.c" "$1/src/microsoft/vulkan/dzn_trace.c"
cp "$tc/mesa-dzn_trace_macros.h" "$1/src/microsoft/vulkan/dzn_trace_macros.h"
meson setup --wipe "$2" "$1" --cross-file "$tc/meson-cross-uwp.ini" --buildtype=release \
	-Dvulkan-drivers=microsoft-experimental -Dgallium-drivers= -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
	-Degl=disabled -Dglx=disabled -Dplatforms=windows -Dllvm=disabled -Dzlib=disabled -Dzstd=disabled \
	-Dexpat=disabled -Dbuild-tests=false -Dmicrosoft-clc=disabled -Dspirv-to-dxil=false -Dvideo-codecs=
ninja -C "$2"

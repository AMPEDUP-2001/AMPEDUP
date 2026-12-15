param([switch]$RunGPU)
$ErrorActionPreference = 'Stop'
$src = (Resolve-Path "$PSScriptRoot/../../src").Path
$hostRoot = (Resolve-Path "$PSScriptRoot/../../..").Path
$deps = 'E:/01_Development/_Shared/03_Tools/takedawn-windeps'
$clang = "$deps/llvm-mingw/bin/x86_64-w64-mingw32-clang.exe"
$exe = Join-Path $hostRoot 'diagnostics/depth_snapshot_gpu_test.exe'
& $clang -std=gnu11 -O2 -Wall -Wextra -Wno-missing-field-initializers `
    -I "$src/d3d" -I "$deps/glslang/include" -I "$deps/vulkan/include" `
    "$PSScriptRoot/gpu_test.c" "$src/d3d/d3d8_combiners_glsl.c" `
    "$deps/glslang/lib/libglslang.a" "$deps/glslang/lib/libglslang-default-resource-limits.a" `
    "$deps/vulkan/lib/libvulkan-1.dll.a" '-Wl,-Bstatic' -lc++ -lunwind '-Wl,-Bdynamic' -o $exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
if ($RunGPU) { & $exe } else { & $exe --compile-only }
exit $LASTEXITCODE

# AMPEDUP! toolkit archive after 1.1

These eight files preserve the remaining local differences from an earlier development checkout. The comparison covered 96 files. Another 62 matched the 1.1 source after accounting for line endings, and 26 matched earlier revisions already in Git history.

The release baseline is [1.1 at 14eabcc](https://github.com/AMPEDUP-2001/AMPEDUP/tree/14eabcc073ddfc4e9c7f3d9257076d2184be6364). Each path below mirrors a path under `Amped-Host/toolkit/`. The build still uses the release tree. Compare individual changes before porting them. Copying these files over 1.1 wholesale would undo later work.

## Changes worth testing

- [MMX helper](templates/runtime/recomp_types.h) and [integer tests](tests/mmx_integer/test_main.c). Look for `MMX_PMADDWD`. Wider intermediate arithmetic preserves the low 32 bits when both products reach the signed overflow boundary. Recheck the generated header and release hashes if adopting it.
- [Movie draw check](src/kernel/nv2a_pb_exec.c). Look for `AMPED_MOVIE_RHW_EXPERIMENT`. The older build checked the geometry before reading the environment variable. Repeat the intro, skip and West Ridge pacing tests against 1.1 before drawing performance conclusions.
- [Language tests](tests/kernel_language_setting/test_main.c). Six extra cases cover numeric input, whitespace, invalid suffixes and out-of-range values.
- [Vulkan depth test helper](tests/vulkan_depth_snapshot/run_gpu_test.ps1). The [diagnostic instructions](../../Amped-Host/toolkit/tests/vulkan_depth_snapshot/README.md) refer to this script. It assumes its original directory under the toolkit, an existing diagnostics directory and a developer-specific dependency path. Adjust those before use.

## Historical references

The [Vulkan renderer](src/d3d/nv2a_pb_vulkan.c), [overlay](src/overlay/overlay_ui.cpp) and [analysis cache](tools/disasm/cache.py) capture earlier implementations. Prefer the current versions for ongoing work.

This archive preserves source only. The files have not been built or tested together against 1.1.

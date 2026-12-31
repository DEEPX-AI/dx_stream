---
glob: "**/*postprocess*"
description: Rules for user postprocess shared libraries (dxpp ABI)
---

# Contextual Rules: Postprocess Libraries

These rules apply to user postprocess libraries loaded by `dxinfer library-file-path`.
Use a built-in dxpp library (`libdxpp_*.so`) when one fits; write a user .so only
for other output formats (e.g. YOLO family, PPU models).

## Naming Conventions

- **Source file**: `<name>_postprocess.c` (C or C++)
- **Build output**: `lib<name>_postprocess.so`
- **Location**: the session directory; pass it to `dxinfer` as an absolute path
- **Template**: `subprojects/dxpp/examples/custom_postprocess/custom_postprocess.c`

## Build

```bash
gcc -shared -fPIC -fvisibility=hidden -O2 -I/opt/deepx/stream/include \
    my_postprocess.c -o libmy_postprocess.so
```

Headers come from the dx-stream package (`/opt/deepx/stream/include/dxpp/`).

## Function Export

- Export exactly one entry, `dxpp_postproc_entry()`, with C linkage
  (`DXPP_EXPORT`, declared in `dxpp/dxpp_postproc.h`)
- It returns a descriptor with `init` / `process` / `deinit`; `init` receives the
  `postprocess-params` string
- There is no `PostProcess(...)` function and no `function-name` property in 4.0
- ABI rules and result types: `docs/source/docs/04_Writing_Your_Own_Application.md` (internal repository only)

## Code Standards

- Handle edge cases: empty output, malformed tensor data, unknown params (fail in `init`)
- No memory leaks: free everything in `deinit`
- Thread-safe: keep state in the instance handle, not in globals

## Testing

```bash
# Verify the entry is exported
nm -D libmy_postprocess.so | grep dxpp_postproc_entry

# Verify no unresolved symbols
ldd libmy_postprocess.so | grep "not found"
```

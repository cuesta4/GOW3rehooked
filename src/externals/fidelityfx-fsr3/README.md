# FSR 3.1.4 upscaler (Linux)

AMD ships the FSR SDK 2.4 upscaler (`../fidelityfx`) only as a Windows DLL, so the Linux build links FSR 3.1.4 from
source. The files under `include/` and `src/` are a subset of the
[FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) v1.1.4
(commit c6efa6bf7f2027b3ec94f28578bb5965eabb9e55, MIT, `LICENSE.txt`): the FSR 3 upscaler component, the Vulkan
backend, the shared helpers and the GLSL passes with the headers they include. `ffx_vk.cpp` has three local fixes,
marked `GOW3`:

- it loads `vkGetBufferMemoryRequirements2` by its core name (the `KHR` name is NULL when the game does not enable
  that extension, as on Mesa);
- it aligns the arrays it carves from the scratch memory to 16 bytes instead of 4 (clang emits aligned vector stores
  into them);
- device-local images fall back to host-visible device memory when a driver has no other kind (llvmpipe, some
  unified-memory GPUs).

The other files belong to this port:

- `ffx_api_fsr3.cpp`: the FFX API entry points `gpu/fsr.cpp` calls, adapted from the SDK's FSR 3 upscale provider.
- `shader_blobs.cpp`: replaces the SDK's pre-built shader permutations. `src/externals/CMakeLists.txt` compiles each
  pass for the options the port uses (plus its 16-bit variant where the SDK has one), and the bindings are read from
  the SPIR-V.
- `compat.h`: the MSVC secure CRT functions the SDK sources call, and the larger opaque context Linux's 4-byte
  `wchar_t` needs.

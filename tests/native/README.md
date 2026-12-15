# Native offscreen smoke suites

Headless tests for `libdxmt-native.dylib`: no swapchain, no window, every test
renders/computes into ordinary resources and reads back through a STAGING
copy, so the same binary runs on macOS and on the headless Apple platforms
(iOS, tvOS, ...).  Output is line-oriented (`[PASS]/[FAIL]/[CRC]/[INFO]`) so
runs are diffable across platforms; the `[CRC]` lines are the rendered-image
checksums to compare.  Exit code is the number of failures.

Covers: device creation + feature levels, CheckFormatSupport,
buffer/texture round-trips (DEFAULT/DYNAMIC/IMMUTABLE/STAGING, mips, partial
copies), staging textures made and freed in turn on reused Metal buffers, draw (basic / deferred-context / cbuffer / textured / instanced),
depth test, additive blending, 4x MSAA resolve, compute (structured buffer +
raw-view atomics), the code DXMT links into a program of its own (a geometry
shader, a hull and domain shader pair, msad4 against its definition, and a 4x
texture's sample positions), EVENT + OCCLUSION queries,
ID3D11Fence with dxmt_event_*,
sRGB render targets, input layouts and stream output refused for a
container longer than the length passed with it, an input slot past 31 or a
fifth stride, buffer updates, copies and structure counts dropped whole when
their range leaves the buffer, and BC1 through every upload path (IMMUTABLE initial
data, UpdateSubresource, staging copy -- including one written after being
recorded on a deferred context -- DYNAMIC initial data / Map(DISCARD) on the
immediate and deferred contexts, the R32G32_UINT reinterpret-alias upload,
staging-to-staging copies, and the FORMAT_SUPPORT2 mask).  All BC tests run
against hardware BC or CPU emulation, whichever the device has;
`DXMT_FORCE_BC_EMULATION=1` forces the emulated path on capable devices and
must produce CRC-identical images.

R8G8_B8G8 and G8R8_G8B8 are checked in D3D's layout, two bytes a texel in
pairs of four bytes: UpdateSubresource of the whole texture, of a box and
of a 3-texel box, each from bytes that end at a guard page, reads nothing
past its rows and reads back the same; a box into a STAGING texture lands
at its texel; a DYNAMIC texture is made; and the textures Metal cannot make
of them (mips, slices, an odd width, a render target, 4 samples) are
refused instead of failing Metal's assertion. At four bytes a texel each
update read into the guard and the STAGING box landed at the wrong byte.

Two threads at once set, read back and drop private data on one texture and
on the DXGI device, each under GUIDs of its own, and every read gives what
its thread wrote; with an unlocked store this aborts on a corrupt heap.
`ID3D11Multithread::Enter`, nested or not, keeps another thread's count of
200000 increments whole; a thread waiting 200 ms for another's Enter
spends no measurable CPU on it, and its own Leave without an Enter is
ignored rather than letting it in early, as the spinning lock did.

Shaders are compiled offline with fxc (SM 5.0), or with `D3DCompile` of
Windows' `d3dcompiler_47.dll`, which fxc uses, and embedded as DXBC
(`shaders_dxbc.h`, regenerate with `xxd -n dxbc_<name> -i <name>.cso`); there
is no d3dcompiler at run time on iOS.  The `.cso` blobs are checked in because
both only run on Windows.

## macOS

```
clang++ -std=c++20 -O1 \
  -I../../include/native/windows -I../../include/native/directx \
  d3d11_test.cpp -o d3d11_test \
  -L../../build-native/src/dxmt-native -ldxmt-native \
  -Wl,-rpath,$PWD/../../build-native/src/dxmt-native
./d3d11_test results.txt
```

## iOS device

Build against the build-ios dylib, wrap in a minimal .app (Info.plist with
`UIFileSharingEnabled`, dylib in `Frameworks/`, rpath
`@executable_path/Frameworks`), sign with a development identity + wildcard
provisioning profile, install and launch with pymobiledevice3
(`apps install` / `developer dvt launch`).  With no argv the binary writes
`Documents/dxmt_results.txt` (and mirrors stderr to `Documents/dxmt_stderr.txt`
-- Metal validation aborts print the reason there, syslog redacts it); pull
both via house_arrest.  If `dvt launch` hangs after a previous instance was
watchdog-killed, reboot the device (`pymobiledevice3 diagnostics restart`).

## Direct3D 12

`d3d12_test.cpp` needs a library built with `-Denable_d3d12=true`, and
directx-native's headers, which Meson's setup fetches.  It checks what a
Windows guest's driver needs from DXMT's Direct3D 12 when an embedder hands it
to one:

- `D3D12_FEATURE_D3D12_OPTIONS1`: wave operations offered at Apple GPUs' 32
  lanes, and lane counts that Windows' runtime takes, which it refuses below 4
  lanes or out of order whether or not wave operations are offered;
- shader model 6.0's wave operations from `cs_wave_sm60.hlsl`, each group of
  them a program of its own (`vote`, `read`, `reduce`, `prefix`, `quad`,
  `small` on minimum precision types, which DXIL gives as 16-bit, `range`
  with lane indices past the wave and the quad, which wrap, and `loop`, a
  waterfall whose lanes take their wave operations in the pass they break
  in), with 32 and 64-bit integer, float and bool values: run over 256
  threads with all lanes active, with the odd and even lanes apart in an if
  and else, and with a third of them returned first, and checked against the
  test's own reckoning over the same lanes;
- wave operations in a pixel shader from `ps_wave_sm60.hlsl`: a triangle whose
  edge leaves quads with helper lanes, and pixels that discard before the
  wave operations, which makes them helper lanes too. Helper lanes take no
  part in the votes, reductions, prefixes and products, on integers, floats
  and 64-bit integers, over values the helper lanes would change, and take
  part in the quad operations, whose layout is D3D's. Its vertex shader
  checks a few wave operations of its own, and `vs_gaps` runs them over 96
  vertices of which every third sits them out, each lane reading its own
  value back by its index;
- no feature claimed below the shader model it arrived with: barycentrics and
  view instancing at 6.1, 16-bit shader ops at 6.2, mesh shaders and sampler
  feedback at 6.5, which the runtime refuses too;
- a list recorded and run with the empty stream output targets and the
  predication off that the translation layers under D3D9On12 and D3D11On12
  bind after every reset;
- a texture committed on a shared heap with directx-native's linear-export
  flag, as a guest's swapchain buffer is: its `CreateSharedHandle`
  descriptor, its memory read through the descriptor's fd after a clear, and
  the same memory cleared through `OpenSharedHandle` and through a Direct3D
  11 device's `OpenSharedResource`, as the guest's compositor opens it;
- a pipeline whose vertex shader comes as a container holding the DXIL
  program alone, as Windows' runtime hands a guest's driver its own shaders
  and Vulkan's Dozen driver's, with no input layout to need a signature;
- shader model 6.2 as the highest, which Windows' runtime holds a program's
  shader model to (Godot's programs are 6.2), with no 16-bit shader ops
  claimed, and a 6.2 compute program from `cs_raw_sm62.hlsl`, whose byte
  address buffer access is DXIL's `RawBufferLoad` and `RawBufferStore`,
  making a pipeline that turns each of 256 words into 3 * word + 1;
- 6.2's raw, structured (float3, 12 bytes), atomic and four-word raw buffer
  access from `cs_bounds_sm62.hlsl`, through table views shorter than their
  buffers: inside the views each word changes as the program says, a load
  past the SRV's end gives 0, a store or an atomic past the UAV's end changes
  nothing, and a four-word load or store over a view's end keeps the words
  inside it;
- buffer views as the device makes them: a view with a first element starts
  there, raw and typed; one starting past its buffer's end, by a first
  element whose byte offset is past 32 bits too, reads 0 and takes no writes;
  and a raw, typed or structured view longer than its buffer stops at the
  buffer's end, leaving the buffer placed after it in the same heap as it
  was;
- a structured UAV's counter, from DXC's DXIL and from fxc's DXBC
  (`cs_dxbc_sm51.hlsl`): one on the 4096-byte placement alignment with 4
  bytes inside its buffer counts there, and one that is a texture, off the
  alignment, or without 4 bytes inside its buffer, by an offset that wraps
  too, is left out, as is no counter: its buffer is not written and each
  thread's count is 0;
- a table CBV of 16 rows over a buffer of 64: a row past its `SizeInBytes`
  reads 0, through `cbufferLoadLegacy` as DXC emits it, through
  `cbufferLoad` (`cs_crafted_cbuffer_load.ll`), which DXC does not emit, and
  through fxc's DXBC at the thread's row and at constant rows 2 and 40;
- programs written by hand whose `dx.op` declarations are not DXIL's
  (`cs_crafted_*.ll`): `createHandle` with its opcode alone,
  `rawBufferStore` with a float index, `rawBufferStore.i32` with an i64
  value, and `cbufferLoadLegacy.i8`, an overload DXIL does not allow for it;
  the converter refuses each and logs why, and the unchanged one, from
  `cs_raw_sm62`, runs. `dxil_assemble.cpp`, built against DXMT's LLVM,
  prints a container's program (`--dis`) and makes a container of a
  program's text;
- the programs of `views.hlsl`, from DXC's DXIL and fxc's DXBC, over views of
  another dimension than they declare: a `Texture2D` over one layer of an
  array, a `Texture2DArray` over a plain view, and the same for 1D, cube,
  depth and 4x textures and for UAVs. Each reads through `GetDimensions`,
  `Load`, `SampleLevel`, `SampleGrad`, gathers, comparisons and atomics, with
  offsets and from a second mip, and from a pixel shader through `Sample`,
  `SampleBias` and `CalculateLevelOfDetail`; the UAV ones are checked to
  change only the texels they name;
- gathers from `cs_gather_sm60.hlsl` over a 4x4 texture and a sampler in
  tables: without an offset, with a constant one, with one from root
  constants and under a branch, each returning the four texels around its
  corner, clamped. `cs_crafted_gather_undef.ll` is the same program with
  offsets undef, as DXIL compilers other than DXC emit the ones a gather
  leaves out, in part, and once optimized; Metal's compiler crashed on the
  gathers DXMT made of them, and each undef part is now 0. Its `cmp`
  program runs GatherCmp over a depth texture with a LESS sampler, from DXC
  and as `cs_crafted_gather_cmp_undef.ll` with the offset and the channel,
  which GatherCmp does not read, undef;
- 6.1's pixel shader inputs from `ps_sm61.hlsl`: SV_ViewID drawing as 0, as
  no pipeline has view instancing, and SV_Barycentrics and
  GetAttributeAtVertex, which the device does not offer, making no pipeline
  against a vertex shader that writes their COLOR0, which the next case draws
  with as the control;
- 6.2's 32-bit denormal modes from `cs_denorm_sm62.hlsl`: each makes a
  pipeline, as 6.2 has no capability bit for them, and runs with the GPU's
  own handling, as Metal may flush denormals and has no control for it.
  "ftz" must give 0 for the smallest normal halved on a GPU that flushes,
  which "preserve" shows; a GPU that keeps denormals keeps them for "ftz"
  too, which the test reports;
- a pixel shader input the vertex shader writes and the pixel shader leaves
  unread, whose DXIL from Windows' `dxilconv.dll` gives it no interpolation
  mode, as D3D9On12's texture coordinates without a texture get
  (`unread_input_sm5.hlsl`, converted with the `dxbc2dxil` probe of OSMates'
  research): it draws the vertex shader's colour;
- programs written by hand (`vs_`, `hs_`, `ds_`, `gs_` and
  `ps_crafted_usage_mask.ll`) whose
  signature elements declare four columns and a usage mask of x alone, as
  Mesa's DXIL compiler gives its inputs', while they read and write all four:
  a quad from a vertex buffer, with and without the geometry shader, and a patch
  through the hull and domain shaders draw the colour their vertices give;
- CPU descriptor handles as a guest hands them back, on every heap type and
  on CPU-only and shader-visible heaps: a random value and 0, a handle into a
  released heap and into the heap made after it (whose start must differ), a
  handle of another heap type, an index one past the end, far past it, run
  out of its field upward and below 0, and copies whose destination or
  source range, whole or split, runs past its heap. Each is refused and
  changes nothing. The test reads the device's refusal counts through
  `dxmt_d3d12_descriptor_refusals`, by reason, as the log holds only the
  first 32 refusals. On a build that decodes a pointer from the handle these
  crash or write outside the heap. Ordinary handle arithmetic still reaches
  every index of a 4096-descriptor heap, copies of the whole heap go
  through, and a UAV at the last index of a CPU-only heap, copied to a
  shader-visible heap's last index, clears its buffer;
- the same forged handles (a random value, 0, a released heap's, a sampler
  heap's, one past an RTV heap's end) beside live resources: the
  `CreateShaderResourceView`, `CreateUnorderedAccessView` (texture and
  buffer), `CreateConstantBufferView`, `CreateRenderTargetView` and
  `CreateDepthStencilView` of a resource, and a list's
  `OMSetRenderTargets` (render target and depth slots, where 0 is an empty
  slot), `ClearRenderTargetView`, `ClearDepthStencilView` and both
  `ClearUnorderedAccessView` calls refuse each one, a single-handle range of
  two render targets from a one-descriptor heap is refused, and the list
  still runs;
- heaps made and released on one thread while another writes and copies
  descriptors through the start it last saw: each write lands in a live
  heap or is refused, and none crashes;
- the same handles as an x86 guest driver holds them in a 32-bit SIZE_T: it
  gives each heap start a window of the heap's size in a 32-bit number
  space, first fit in 64 KiB granules, and translates by the window's
  offset. Indices from 32-bit arithmetic reach their heap up to 0xFFFFF
  descriptors and one past the end is refused; 48 heaps made back to back
  each get a window of their own; a heap made after a release, while the
  released heap's window is still open, as the driver closes it only after
  sending the release, gets its own window and keeps it once the old one
  closes and another heap opens in its place; and a UAV clear runs through
  32-bit handles end to end. A build that decodes a heap pointer from the
  handle crashes on the write one past the end, and without it fails both
  window cases: 10 of the 48 heaps shared a window, as heaps 128 bytes
  apart got starts 16 apart, and every heap made after a release took the
  released one's start and so its closing window;
- heaps bound with `SetDescriptorHeaps` outlive the application's release
  until the list's allocator is reset, binding twice keeps one reference,
  and the heap's handles are refused after the reset;
- a root signature the application built: 64 DWORDs of root cost make one,
  65 constants or 33 root UAVs do not, nor a container a byte longer than
  the length passed with it, and a root parameters offset past the blob's
  end is refused by `D3D12CreateRootSignatureDeserializer` and
  `CreateRootSignature`;
- a list executed after its allocator was reset is skipped, and runs again
  once reset onto the allocator;
- WriteToSubresource with a box whose right or bottom edge comes before its
  left or top returns E_INVALIDARG and leaves the texture as it was;
- BC1 and BC3 boxes on 4-texel block edges, one ending at a 6x6 mip's edge
  too, written with WriteToSubresource and read back the same with
  ReadFromSubresource, and boxes off the block edges refused by both;
- the copyable footprints of R8G8_B8G8 and G8R8_G8B8: 12 bytes for a row
  of 6 texels, and a 3-texel mip as a whole pair and a half, 8 bytes;
- `WriteBufferImmediate` into a 256-byte buffer: the last aligned word is
  written, while destinations 3 bytes from the end, 1 byte into the last
  word and 2 bytes in from the start are skipped. Without the check the
  last word reads 0x33333311 and two other words change;
- `ClearUnorderedAccessViewUint` on a view of words 16 to 31, typed and
  raw, with a rect over the whole buffer and one starting before it: only
  the view's words are cleared. Without the clip the clear covers words 0
  to 63, or 0 to 19;
- two threads executing a list and signalling a fence of their own 3000
  times each on one queue the GPU waits on, so both meet it full and race
  for each slot it frees: every signal lands once the wait ends. With the
  slot wait outside the commit lock this crashes or hangs;
- a fence signalled down to 5 and up to 10 again 20000 times while two
  threads read its value and wait on it, and a queue waits on it and
  signals: every read gives 5 or 10. Without the lock on its event this
  crashes;
- views Metal cannot make of a 64x32 texture of 3 levels and 4 slices
  (levels or slices past its end, none of them, a 3D view, a cube view of a
  non-square texture) are written null, for SRVs, UAVs and RTVs, and a view
  inside it still clears; resolves from a single-sampled texture, into a
  multisampled one or into one of another size are left out of the list.
  Each of these fails Metal's assertion without the check.

The handle, heap, root signature, allocator, box, `WriteBufferImmediate`,
clear, queue, fence, view and resolve cases run each in a process of their
own (`d3d12_test --only <name>`), so one that crashes the library counts as
a failure and the rest still run.

Its DXIL shaders are compiled offline with dxc and embedded (`shaders_dxil.h`,
regenerate with `xxd -n dxil_<name> -i <name>.cso`, the command line is at the
top of each `.hlsl`); its two DXBC programs are in `shaders_dxbc.h`.

Same output format, no `[CRC]` lines.

```
clang++ -std=c++20 -O1 \
  -I../../include/native/mingw-w64 -I../../include/native/windows \
  -I../../include/native/directx -I../../subprojects/directx-native/include \
  d3d12_test.cpp -o d3d12_test \
  -L../../build-native/src/dxmt-native -ldxmt-native \
  -Wl,-rpath,$PWD/../../build-native/src/dxmt-native
./d3d12_test
```

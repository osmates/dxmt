# Native offscreen smoke suites

Headless tests for `libdxmt-native.dylib`: no window, every test but the swap
chain's renders/computes into ordinary resources and reads back through a STAGING
copy, so the same binary runs on macOS and on the headless Apple platforms
(iOS, tvOS, ...).  Output is line-oriented (`[PASS]/[FAIL]/[CRC]/[INFO]`) so
runs are diffable across platforms; the `[CRC]` lines are the rendered-image
checksums to compare.  Exit code is the number of failures.

Covers:

- device creation, feature levels and CheckFormatSupport;
- buffer and texture round trips (DEFAULT, DYNAMIC, IMMUTABLE, STAGING, mips,
  partial copies), staging textures made and freed in turn on reused Metal
  buffers, and IMMUTABLE textures filled by UpdateSubresource and copied from
  right after;
- a DEFAULT constant buffer updated before each of 1600 draws, immediate and
  deferred, with a GPU copy into some of the updates: each draw sees its own;
- draws (basic, deferred context, cbuffer, textured, instanced), depth test,
  additive blending, 4x MSAA resolve and sRGB render targets;
- compute (structured buffer and raw-view atomics);
- the code DXMT links into a program of its own: a geometry shader, a hull
  and domain shader pair, msad4 against its definition, and a 4x texture's
  sample positions;
- draws with 16-bit indices, none and 32-bit ones in turn, through a geometry
  shader and through a hull and domain shader pair;
- EVENT and OCCLUSION queries, and ID3D11Fence with `dxmt_event_*`;
- input layouts and stream output refused for a container longer than the
  length passed with it, an input slot past 31 or a fifth stride;
- buffer updates, copies and structure counts dropped whole when their range
  leaves the buffer;
- BC1 through every upload path: IMMUTABLE initial data, UpdateSubresource,
  staging copies (one written after being recorded on a deferred context
  too), DYNAMIC initial data and Map(DISCARD) on the immediate and deferred
  contexts, the R32G32_UINT alias upload, staging-to-staging copies, and the
  FORMAT_SUPPORT2 mask. These run on hardware BC or CPU emulation, whichever
  the device has; `DXMT_FORCE_BC_EMULATION=1` forces the emulated path and
  must give CRC-identical images;
- calls with nothing behind them (tiled resources, a resolve of integers, a
  command list executed on a deferred context, `IDXGIDevice::CreateSurface`,
  a swap chain for a window): each is left out and counted in
  `dxmt_unsupported_calls`, and the context goes on. Copies between a buffer
  and a texture change neither, a bad usage is E_INVALIDARG, and Map on
  DEFAULT resources is not claimed;
- views: a buffer view is cut at its buffer's end and refused from there on,
  by an offset that wraps 32 bits too, and in a format no texel buffer has; a
  3D target's planes are held to its level; and every DXGI format as each
  kind of view of a colour and of a depth texture is made and cleared, or
  refused. Metal ends the process on a view it cannot make;
- `ClearView` on typed, raw and structured buffer UAVs clears the view's 16
  words, or the 4 a rect names from the view's start, and on a colour and a
  depth view the whole of it or the rect; a pointer with no rects stands for
  the whole view;
- a blend, depth or stencil state past D3D's enums, a sampler with no address
  mode and a rasterizer state with no sample count are refused, and draws with
  no target take 1 to 16 forced samples and viewports of any width.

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
200000 increments whole, whether or not `SetMultithreadProtected` asked for
it; a thread waiting 200 ms for another's Enter spends no measurable CPU on
it, and neither its own Leave without an Enter nor a change of the protection
lets it in early.

Tests that can take the process down run in a process of their own on macOS,
listed in `kIsolatedTests`; `./d3d11_test --only <name>` runs one.  They cover:

- shaders that declare registers up to and past the last slot of each kind, in
  every stage
- containers, signatures and programs whose counts, offsets and lengths don't
  fit what they are in
- every `Create*Shader` call refuses a container with a DXIL program, next to a
  DXBC one as well
- programs whose blocks don't pair up, or whose functions call themselves, and a
  geometry shader that loops with nothing to do.
  Those that work are drawn only with `DXMT_TEST_DRAW_BLOCKS=1`: converted
  wrong, one can hang the GPU for the whole Mac
- pixel and compute shaders with operands they don't declare, an empty write
  mask, or an operand or an operation of another stage
- registers, temporaries, instructions, geometry shader vertices and instances
  and control points up to and past their limits, with the process held to 2 GB,
  and the line in the log that says why a program is refused
- atomics on raw and structured views of part of a buffer, inside the view and
  past its end
- a UAV and a render target of a 3D texture's planes from any first one: loads,
  stores, atomics and the size a shader sees cover planes 0 to WSize - 1 from
  FirstWSlice and none past them, and clears and layered draws reach those
  planes only; ranges past the level are refused
- NV12 textures as Media Foundation's decoder output takes them: made with
  initial data, written through a mapped STAGING texture, copied whole and by
  even boxes between DEFAULT and STAGING ones, updated by a box whose chroma
  rows follow its luma rows, read in a shader through R8 and R8G8 views of one
  plane, cleared as a render target and a UAV of one plane; odd boxes change
  nothing, and odd sizes, levels, samples, depth, cubes and DYNAMIC are refused
- children that outlive every other reference to their device, and a device
  freed with its own objects bound
- a device released while the GPU and the pipeline threads still use it
- textures past the limits, or whose linear size takes more than 32 bits
- initial data whose pitch is longer than a row
- textures made in large numbers, or after others were freed, which take their
  own data or zeros
- updates above 4 GiB, the largest only with `DXMT_TEST_LARGE=1`
- registers between stages, render targets, hull shader forks and tessellation
  factors up to and past D3D11's limits
- copies between formats of one family and of two, between blocks and texels,
  and of more than the destination has room for
- copies both ways between every pair of D3D10.1's format conversion table,
  R32 with R9G9B9E5 and texels with blocks of their size, whole and by level
- one immediate and one deferred context used from four threads each, with
  `SetMultithreadProtected` never called
- three deferred contexts that need variants of one shader at once: alone, behind
  a geometry shader and behind a hull shader
- draws of fewer vertices than a patch takes, only with
  `DXMT_TEST_DRAW_SHORT_PATCHES=1`: drawn wrong, one can hang the GPU for the
  whole Mac
- a command list finished with sixteen queries begun and not ended
- a device released after a thread ended inside `ID3D11Multithread::Enter`
- staging buffers written, copied and mapped again before the GPU is done
- a fence wait after a dispatch that had no shader
- thread groups and group memory up to and past D3D11's limits, a shader without
  a group, and a dispatch whose shader takes more group memory than Metal has,
  between two that work
- shared textures on memory from `dxmt_set_shared_memory`, which gets back each
  size it gave once, after a texture that failed too, and none for an opened one
- two devices that share a texture: flushed work in the order it was flushed,
  a write to a texture the other device just made, a fence waited for before it
  is signaled, and a device released with work in flight
- `Map` of a staging texture's subresources and of ones it doesn't have
- structured buffers of every usage, with strides that are and aren't allowed,
  and their views without a description
- a swap chain on a layer that no window shows, which the test gives DXMT as
  Wine's Mac driver would: one too large isn't made, a resize to one leaves the
  buffer as it was, and it presents on one thread while another resizes it

Shaders are compiled offline with fxc (SM 5.0), or with `D3DCompile` of
Windows' `d3dcompiler_47.dll`, which fxc uses, and embedded as DXBC
(`shaders_dxbc.h`, regenerate with `xxd -n dxbc_<name> -i <name>.cso`); there
is no d3dcompiler at run time on iOS.  The `.cso` blobs are checked in because
both only run on Windows.

## macOS

```
clang++ -std=c++20 -O1 \
  -I../../include/native/windows -I../../include/native/directx \
  -I../../subprojects/directx-native/include \
  d3d11_test.cpp -o d3d11_test \
  -L../../build-native/src/dxmt-native -ldxmt-native \
  -lobjc -framework Foundation \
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

`d3d12_test.cpp` needs a library built with `-Denable_d3d12=true`.  It checks
what a Windows guest's driver needs from DXMT's Direct3D 12 when an embedder
hands it to one:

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
- programs written by hand whose `dx.op` declarations or entry points are not
  DXIL's (`cs_crafted_*.ll`): `createHandle` with its opcode alone,
  `rawBufferStore` with a float index, `rawBufferStore.i32` with an i64
  value, `cbufferLoadLegacy.i8`, an overload DXIL does not allow for it,
  entry points without a thread group, without a body or with a null
  signature element, fp128, a vector and an array of 4096 as values, a type
  100 deep, one that holds itself, 2^40 empty structs, group memory of 2^64
  bytes, an atomic with a sync scope of its own, and a domain and a geometry
  shader's operations in a compute shader;
  the converter refuses each and logs why, and the unchanged one, from
  `cs_raw_sm62`, runs. `dxil_assemble.cpp`, built against DXMT's LLVM,
  prints a container's program (`--dis`) and makes a container of a
  program's text;
- the value of each arithmetic operation the converter takes
  (`cs_crafted_operations.ll`), where D3D defines one LLVM or Metal does not
  too: a division by 0, bits of 0, fields past bit 31, NaN and infinity;
- a structured buffer of minimum precision values, stored by shader model 6.0
  (`cs_min_precision_sm60.hlsl`);
- the 16 logic ops between the two colors of `ps_logic_uint.hlsl` (compiled with
  fxc), in an integer target, which D3D11On12 needs for feature level 11_1;
- `clip` followed by the rest of its block, derivatives and 16-bit integer
  inputs (`ps_clip_sm60.hlsl`): the pixel it keeps and the one it drops;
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
  through the hull and domain shaders draw the colour their vertices give, and
  `ps_crafted_vertex_index.ll`, which reads an input by vertex, is refused;
- the programs `craft_metadata.py` makes, with `dxil_assemble`, of the ones
  above and one edit each to the metadata that sizes the converter's arrays
  and loops: a signature element with 2^24, 2^20 or no rows, past the 32nd
  register, before the first column, with fewer semantic indices than rows,
  with half ones, or null; 2^31 control points, 33 instances, 2^32 threads, a
  fourth domain; a hull shader without its state or its patch constant
  function, its state in a vertex shader, and an entry point without a body.
  Each is refused for its reason;
- the programs of `signatures.hlsl`: an element of three rows out of a
  geometry and out of a domain shader reaches the pixel shader row by row, 31
  rows beside SV_Position fill the 32 registers, and `EvaluateAttribute` at a
  sample, the centroid and an offset reads each of two inputs DXC packs into
  one register;
- the programs of `layers.hlsl`: 1D, 2D, cube and depth arrays sampled,
  gathered and compared at layers -1, -0.4, 1, 2, 3 and 1000 of a view that
  starts past the texture's first layer read layer 0 for the first two and
  the view's last from there on;
- a 1D texture and array under a linear filter with a border, from DXC's DXIL
  and fxc's DXBC, read their one row with none of the border, and a
  derivative along it alone picks the level;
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
- a list records only between a `Reset` that succeeds and its `Close`. A
  `Reset` onto an allocator another list is recording into, or one of another
  type, fails and leaves the list closed with what it recorded before. One
  call of every kind on a closed list, between another list's draws on the
  same allocator, changes nothing, and the draws give their pixel;
- 200 and 1000 occlusion queries in one list, each with a draw of its own
  sample count or none, resolved in the list and as it closes, and one whose
  heap is released before the list closes;
- a list that records more than 256 MB, with a bundle executed 1024 times,
  one `ResolveQueryData` of 2^23 queries or 600000 draws with 512 bytes of
  arguments each, fails to close, the process grows by no more than that, the
  allocator takes the next list after a reset, and the list itself resets and
  draws again;
- lists with 12 MB of draw arguments, direct and with a geometry shader, and
  16384 draws or 32768 dispatches in one `ExecuteIndirect`, each adding one to
  a texel or a word of its own: every one lands once, and a `Reset` gives the
  memory back. Over 131072 commands in one call are left out, and 2^20 + 1
  words go through one `WriteBufferImmediate`;
- a list whose `Close` failed over a query with a begin or an end alone, the
  heap released after it, resets and counts the samples of its next query;
- 8 allocators released without a `Reset`, each with a list that drew into a
  16 MB target of its own, closed or still open, leave the device's memory
  use as it was;
- descriptor heaps of D3D12's most descriptors are made, 1,000,000 views or
  2,048 samplers for shaders and 0xFFFFF otherwise, and one more is refused.
  A heap that gets no memory returns E_OUTOFMEMORY;
- a command signature that sets 64 root values, 32 vertex buffers and an
  index buffer is made. More root values, constants past their parameter, a
  33rd slot, over 98 arguments, and one without a draw or with an argument
  after it are refused;
- a queue's `Signal` and `Wait` without a fence return E_INVALIDARG;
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
  raw: a rect over the whole buffer, or starting before it, clears those
  words, and one of elements 2 to 5 clears words 18 to 21;
- clears far into a 2 GiB buffer: 16 words at 2 GiB through a raw view, the
  last 16 of the 2^28 texels Metal's texel buffers have through a typed one,
  and none through a typed view past them, which is null;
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
  inside it still clears;
- view fields past the bits Metal's view has for them (level 16, slice 4096,
  4097 slices), formats of another texel size and blocks: a clear through
  each changes nothing, while a slice count of -1 clears the slices from the
  first one on and no others;
- a 3D texture's planes as a render target and as a UAV, read back plane by
  plane: 2 to 4 of 8, the rest from plane 6, and the rest from plane 1 of the
  second level clear those planes; a range past the level's last plane, or of
  none, clears nothing;
- every DXGI format as an SRV, UAV, RTV or DSV of 25 textures and a buffer,
  each cleared as integers and as floats where it can be, ends with every
  list run. Metal ends the process on a view it cannot make;
- resolves from a single-sampled texture, into a multisampled one or into one
  of another size are left out of the list;
- `ResolveSubresourceRegion`, read back texel by texel: a 32x16 region lands
  at (16, 8) and nowhere else, no region resolves the whole, and a region past
  the end, the minimum of the samples and integers are left out;
- a draw from a vertex buffer through a bundle gives the pixel it gives on the
  list, the bundle reset right after `ExecuteBundle`. A bundle still recording, one whose
  `Close` failed for a call bundles do not have, a direct list, and none at
  all are left out, and a queue does not run a bundle;
- calls Metal has nothing for, on a list that still runs: predication by a
  buffer, `AtomicCopyBufferUINT` and `UINT64`, view instance masks, sample
  positions, tiles, copies between two buffers with `CopyTextureRegion`,
  render target views of a buffer or of a second plane, and swap chains for a
  window. Each counts in `dxmt_unsupported_calls` under its kind;
- `CheckFeatureSupport` claims no tiled, video, overlay or logic-op format
  support, each of the formats it gives as render targets makes one, BC7 is
  sampled only, and integers do not resolve;
- every feature `d3d12.h` names gets an answer, not supported where DXMT has
  nothing, such as queue priorities past normal, with a size of its own only;
  unknown features fail;
- a pipeline with more than 8 targets, a blend, depth or stencil enum past
  D3D's, or a sample count that is none is refused, and so is one for each
  DXGI format that is no colour target. One forced to 8 or 16 samples draws
  with the most the device has;
- `CopyBufferRegion`, `CopyTextureRegion` and `ResolveQueryData` up to the last
  byte of a buffer, footprint or subresource are made, and past it, with
  offsets and pitches up to 2^64 and 2^32, or pitches too small for a row or a
  slice, change nothing. Occlusion queries
  on a heap of timestamps stay inside it;
- eight threads make views of one texture and one buffer and record clears
  through them, and every level of every slice ends with its own colour;
- `CopyTextureRegion` between colour textures, blocks, depth and stencil
  planes and buffer footprints: pairs of one texel size land, the others
  change nothing, and the buffer placed after the footprint's stays as it was;
- copies out of a 4x texture: none into a buffer or a single-sampled texture,
  by `CopyTextureRegion` or `CopyResource`, all of it into another 4x texture,
  and a 4x texture of depth and stencil is counted as an unsupported copy;
- `CopyResource` and `CopyTextureRegion` between formats that take each other's
  bytes: every pair of Direct3D 10.1's conversion table, a format and its sRGB
  or typed sibling, and colour and depth, both ways, over three levels of two
  slices;
- each level of block compressed textures of 16x16, 16x4 and 4x16 lands in
  every level with as many blocks, down to 1x1;
- textures up to Direct3D 12's sizes, slices and levels are made, 0 levels as
  the full chain, and one more of each is refused. Every level of square, long,
  3D and 1D textures takes `WriteToSubresource`, one past the last doesn't, nor
  do multisampled and depth-stencil textures;
- `WriteBufferImmediate` reaches every address some buffer on a heap holds, and
  no other, with buffers placed over each other and released in any order, and
  a draw takes its indices from under a smaller buffer;
- an indexed draw without an index buffer is left out, direct or indirect, and
  an indirect one whose signature brings its own is made;
- an indirect command's vertex buffer goes to the slot it names in a pipeline
  of slots 2 and 5, one for slot 7 changes nothing, and its indices are read
  in the format of its own view. Each with a vertex shader alone, a geometry
  shader and tessellation;
- a tessellation draw of 1 or 2 vertices of a 3-point patch, or of triangles,
  draws nothing, direct, indexed or indirect. The test counts the mesh draws
  that reach Metal's encoder and stops big and indirect ones there, since one
  of 2^30 threadgroups hangs the GPU;
- a colour and a depth clear with no rects clear the whole view, with a
  pointer or without, and one rect clears itself alone;
- buffers of 1 TB and more and a texture of 8 TB give `E_OUTOFMEMORY`;
- a pipeline without a root signature uses its shader's own, and one whose
  shader has none either isn't made; a root signature over 64 DWORDs is refused;
- a descriptor never written in a CPU-only heap, copied to a shader-visible
  one, reads as zero. Freed memory holds another buffer's address first, and
  the heaps have 65536 descriptors, as macOS zeroes smaller blocks itself.

The cases in `kIsolatedTests` run each in a process of their own
(`d3d12_test --only <name>`), so one that crashes the library counts as a
failure and the rest still run.

Its DXIL shaders are compiled offline with dxc and embedded (`shaders_dxil.h`,
regenerate with `xxd -n dxil_<name> -i <name>.cso`, the command line is at the
top of each `.hlsl`); its two DXBC programs are in `shaders_dxbc.h`.

Same output format, no `[CRC]` lines.

```
clang++ -std=c++20 -O1 \
  -I../../include/native/mingw-w64 -I../../include/native/windows \
  -I../../include/native/directx -I../../subprojects/directx-native/include \
  d3d12_test.cpp -o d3d12_test \
  -L../../build-native/src/dxmt-native -ldxmt-native -lobjc \
  -Wl,-rpath,$PWD/../../build-native/src/dxmt-native
./d3d12_test
```

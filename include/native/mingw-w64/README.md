# mingw-w64's Direct3D 12 headers for the native build

`d3d12.h` and `d3d12sdklayers.h` from mingw-w64 at
[57b59503](https://github.com/mingw-w64/mingw-w64/tree/57b595039040eaa15bece85b7cc71d952281b269/mingw-w64-headers/include),
unchanged. The native build searches this folder before `include/native/directx`, whose 2022 mirror predates the
`ID3D12Device` revisions and types DXMT's Direct3D 12 uses. A Windows build takes the same headers from its toolchain.

WIDL generated them from mingw-w64's `d3d12.idl` and `d3d12sdklayers.idl`, which come from Wine under the
LGPL-2.1-or-later, the licence of DXMT itself.

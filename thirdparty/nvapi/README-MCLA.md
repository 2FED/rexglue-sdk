# NVIDIA NVAPI SDK headers (vendored, MIT)

Source: https://github.com/NVIDIA/nvapi, commit 51e5aae4bc40c3ccd3fb7d4dfd94256e7bfc496e
(branch main, fetched 2026-11-12 through raw.githubusercontent.com). Files are byte-identical to
that commit. Licence: MIT (SPDX header in every file; License.txt from the same commit).

Used by src/ui/d3d12/d3d12_low_latency.cpp for the Reflex types (nvapi.h) and the interface ids
(nvapi_interface.h). Only headers are vendored: nvapi64.lib and nvapi64.dll are not bundled or
linked; the driver's nvapi64.dll is taken from the process or System32 at run time.

| File | Bytes | SHA-256 |
|---|---|---|
| License.txt | 1248 | 84726B60C17FE0F71F92A6C074C3D4087370886EBA5D21CCC4EC55DB37D6C8BA |
| nvapi.h | 1393432 | 9F301D0B362A017143D833CCB64D55B2D9CBD6A5C9705C11032C1D74335A6858 |
| nvapi_interface.h | 31781 | 57DC6D5651B5811B5E76E3AD07B37B40DC1A16B50DA571F262F20AE3F31326BB |
| nvapi_lite_common.h | 43711 | 06AD8425F599025043FD8ACB9AC35AB41B4F25DD314EDD5EDEDED14F93884DDE |
| nvapi_lite_d3dext.h | 10093 | 2322DB28A2F7384FF6DF6FD1110B48E99660FA29956A2CBCD28A9D7157017E1A |
| nvapi_lite_salend.h | 27072 | 92017F8E26F585601F4EAAC475FA9E542EAA2F99A80E376DDE52F2F73AB18E67 |
| nvapi_lite_salstart.h | 26409 | 9DB770E52947B33D68B0C1F17BC21EDD9D736B824CCECEE2C5C527D48A89BE93 |
| nvapi_lite_sli.h | 14268 | 2A9C75FAECB32BC7A5237A4B83CC28A6A488C75493E44BF28688ABF3FEC01A34 |
| nvapi_lite_stereo.h | 29647 | BD6FE69136CFF36C73A9967A7CEF37186791D9B7C3EB3AE7AC61B4EFA628325B |
| nvapi_lite_surround.h | 6205 | 197AD1E4762B2243904B0A13418747436AE70E4824099BF56BE4804C4C29956F |

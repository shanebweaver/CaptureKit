# CaptureKit

Windows-native screen, video, and audio capture for .NET apps.

CaptureKit 2.0 requires .NET 11. The 1.x packages remain available for .NET 10 consumers.
To build this repository, install the .NET 11 SDK and Visual Studio with the Desktop development with C++ workload, then run `./build.ps1`.

The repo produces two packages:

- `CaptureKit.Abstractions`: public capture contracts and data types.
- `CaptureKit.Windows`: Windows implementation plus native Windows assets for x64 and ARM64.

The native implementation uses Windows Graphics Capture, Media Foundation, WASAPI, Direct3D 11, WIC, and WIL.

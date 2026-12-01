# NoxNet

Standalone C++20 authoritative client/server networking library built on **Valve GameNetworkingSockets** (`GnsTransport`) and an in-memory `LoopbackTransport` for local play and automated testing.

## Features

- **Transport & Session Layer:**
  - `GnsTransport` (real UDP via GameNetworkingSockets) & `LoopbackTransport` (in-process with lag/jitter/loss emulation)
  - `NetServer`, `NetClient`, `NetSession` (direct `Host`, `Join`, `Leave`, `Status` API)
  - `NetBuffer` (`NetWriter` / `NetReader` with varints & bounds checking) and `NetProtocol` (handshake, compatibility checks, disconnect reasons)
- **State Replication & Compression:**
  - `NetQuantize` (fixed-point positions and smallest-three quaternion compression)
  - `NetSnapshot` (per-entity acknowledged baselines, delta compression, priority bandwidth budgeting)
  - `NetRelevancy` (spatial relevancy grid, owner/always-relevant rules, streamed level visibility, timeout hysteresis)
  - `INetWorldAdapter` & `NetReplication` (100% engine-agnostic world bridge with optional parallel per-client snapshot encoding via `NoxNet::SetParallelForCallback`)
- **Gameplay Networking:**
  - `NetPrediction` (`InputFrame`, `InputQueue`, `PredictionHistory`, `InterpolationBuffer`, `NetClock`)
  - `NetLagCompensation` (`LagCompensationHistory`, historical Box/Sphere/Capsule rewind & raycasts)
  - `NetPhysicsReplication` (predictive interpolation for dynamic rigid bodies)
  - `NetAnimation` (replicated animator parameters & montages)
- **Zero Engine Coupling:**
  - Configurable callbacks: `NoxNet::SetLogCallback`, `NoxNet::SetProfilerCallbacks`, `NoxNet::SetParallelForCallback`.

## Quick Start (Windows x64)

```bat
scripts\install_dependencies.bat
scripts\setup_build.bat
```

Open `build\NoxNet.slnx` in Visual Studio 2026 or JetBrains Rider, or build from the CLI:

```bat
cmake --build build --config Release --parallel
build\Release\NoxNetTest.exe
```

## CMake Integration

```cmake
add_subdirectory(NoxNet)
target_link_libraries(YourTarget PRIVATE NoxNet::NoxNet)
```

## License

MIT — see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

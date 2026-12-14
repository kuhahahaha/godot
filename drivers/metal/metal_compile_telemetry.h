#pragma once

#include <atomic>

// Process totals include local RenderingDevices. Count every source attempt,
// even if it fails. An unchecked pipeline creation cannot prove an archive hit.
namespace MetalCompileTelemetry {
inline std::atomic<unsigned long long> builtin{ 0 };
inline std::atomic<unsigned long long> prewarm{ 0 };
inline std::atomic<unsigned long long> lazy_render{ 0 };
inline std::atomic<unsigned long long> lazy_compute{ 0 };
inline std::atomic<unsigned long long> lazy_other{ 0 };
inline std::atomic<unsigned long long> async_source{ 0 };
inline std::atomic<unsigned long long> render_tool{ 0 };
inline std::atomic<unsigned long long> container_tool{ 0 };
inline std::atomic<unsigned long long> binary_loads{ 0 };
inline std::atomic<unsigned long long> glslang{ 0 };
inline std::atomic<unsigned long long> spirv_hits{ 0 };
inline std::atomic<unsigned long long> render_pso_hits{ 0 };
inline std::atomic<unsigned long long> compute_pso_hits{ 0 };
inline std::atomic<unsigned long long> unchecked_pso{ 0 };
inline std::atomic<unsigned long long> strict_pso_misses{ 0 };
} // namespace MetalCompileTelemetry

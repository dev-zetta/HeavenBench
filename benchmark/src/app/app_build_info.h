/*
 * HeavenBench — Compiled application build identity
 *
 * Version/architecture strings injected by CMake for heaven_benchmark.
 */
#ifndef HEAVENBENCH_SRC_APP_APP_BUILD_INFO_H_
#define HEAVENBENCH_SRC_APP_APP_BUILD_INFO_H_

#include "benchmark/build_info.h"

#ifndef HEAVENBENCH_VERSION
#define HEAVENBENCH_VERSION "unknown"
#endif

#ifndef HEAVENBENCH_ARCHITECTURE
#define HEAVENBENCH_ARCHITECTURE "unknown"
#endif

namespace heaven {

inline const ApplicationBuildInfo kApplicationBuildInfo{
    HEAVENBENCH_VERSION,
    HEAVENBENCH_ARCHITECTURE,
};

} // namespace heaven

#endif // HEAVENBENCH_SRC_APP_APP_BUILD_INFO_H_

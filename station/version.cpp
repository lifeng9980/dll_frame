#include "IR_station.h"
#include "station/version.h"
#include "ir_build_info.h"

#include <cstddef>

#ifndef IR_STATION_VERSION
#define IR_STATION_VERSION "0.0.0"
#endif

#ifndef IR_SDK_SOURCE_COMMIT
#define IR_SDK_SOURCE_COMMIT "unknown"
#endif

#ifndef IR_SDK_ABI_VERSION
#define IR_SDK_ABI_VERSION 0u
#endif

#ifndef IR_SDK_BUILD_ID
#define IR_SDK_BUILD_ID "abi0|unknown|unknown|unknown|unknown"
#endif

#ifndef IR_SDK_BUILD_ID_RECORD_PREFIX
#define IR_SDK_BUILD_ID_RECORD_PREFIX "IRSDK-ID/"
#endif

#ifndef IR_SDK_BUILD_ID_RECORD
#define IR_SDK_BUILD_ID_RECORD IR_SDK_BUILD_ID_RECORD_PREFIX IR_SDK_BUILD_ID
#endif

namespace {
// One bounded, self-identifying record: prefix + payload + NUL. IR_StationBuildId() returns a
// pointer to the payload of this very storage, so the bytes packaging scans and the string the
// query reports can never diverge. Bytes before the record do not matter: the prefix anchors it.
constexpr char kBuildIdRecord[] = IR_SDK_BUILD_ID_RECORD;
constexpr size_t kBuildIdPayloadOffset = sizeof(IR_SDK_BUILD_ID_RECORD_PREFIX) - 1;
static_assert(kBuildIdPayloadOffset < sizeof(kBuildIdRecord), "build identity record is empty");
} // namespace

extern "C" const char *IR_StationVersion(void)
noexcept{
    return IR_STATION_VERSION;
}

extern "C" uint32_t IR_StationAbiVersion(void)
noexcept{
    return IR_SDK_ABI_VERSION;
}

extern "C" const char *IR_StationBuildId(void)
noexcept{
    return kBuildIdRecord + kBuildIdPayloadOffset;
}

namespace ir::station {
const char *sourceCommit() noexcept
{
    return IR_SDK_SOURCE_COMMIT;
}
}

#include "IR_analysis.h"
#include "IR_metric_host.h"
#include "IR_recipe.h"
#include "IR_station.h"
#include <nlohmann/json.hpp>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;
using Json = nlohmann::json;

namespace {

int gFailures = 0;
void check(bool cond, const char *label, int line);
#define CHECK(cond) check((cond), #cond, __LINE__)

void check(bool cond, const char *label, int line)
{
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << label << '\n';
        ++gFailures;
    }
}

std::string utf8(const fs::path &p)
{
    const auto u = p.u8string();
    return {reinterpret_cast<const char *>(u.data()), u.size()};
}

fs::path fromUtf8(const std::string &s)
{
    return fs::path(std::u8string(s.begin(), s.end()));
}

std::string readText(const fs::path &p)
{
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

class TempDirGuard {
public:
    explicit TempDirGuard(const std::string &suffixUtf8)
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::string name = "ir_plugin_test_" + suffixUtf8 + "_" + std::to_string(stamp);
        dir_ = fs::temp_directory_path() / fromUtf8(name);
        std::error_code ec;
        fs::remove_all(dir_, ec);
        fs::create_directories(dir_);
    }
    ~TempDirGuard()
    {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    const fs::path &path() const { return dir_; }

private:
    fs::path dir_;
};

void write2x2Fixture(const fs::path &dir, int32_t framesCount = 2)
{
    fs::create_directories(dir);
    std::vector<uint16_t> pixels;
    for (int32_t f = 0; f < framesCount; ++f) {
        const uint16_t base = static_cast<uint16_t>(f * 2);
        pixels.push_back(static_cast<uint16_t>(20 + base));
        pixels.push_back(static_cast<uint16_t>(40 + base));
        pixels.push_back(static_cast<uint16_t>(60 + base));
        pixels.push_back(static_cast<uint16_t>(80 + base));
    }
    {
        std::ofstream raw(dir / "frames.raw", std::ios::binary);
        raw.write(reinterpret_cast<const char *>(pixels.data()),
                  std::streamsize(pixels.size() * sizeof(uint16_t)));
    }
    {
        std::ofstream csv(dir / "frames.csv", std::ios::binary);
        csv << "frame_index,width,height,stride_bytes,pixel_format,bit_depth,endianness\n";
        for (int32_t f = 0; f < framesCount; ++f)
            csv << f << ",2,2,4,RAW16_LE,16,little\n";
    }
}

void writeU32Fixture(const fs::path &dir)
{
    fs::create_directories(dir);
    const uint32_t pixels[]{70000, 71000, 72000, 73000,
                            70002, 71002, 72002, 73002};
    {
        std::ofstream raw(dir / "frames.raw", std::ios::binary);
        raw.write(reinterpret_cast<const char *>(pixels), sizeof(pixels));
    }
    {
        std::ofstream csv(dir / "frames.csv", std::ios::binary);
        csv << "frame_index,width,height,stride_bytes,pixel_format,bit_depth,endianness\n"
            << "0,2,2,8,RAW32_LE,20,little\n"
            << "1,2,2,8,RAW32_LE,20,little\n";
    }
}

std::string pluginFilename(const char *stem)
{
#ifdef _WIN32
    return std::string(stem) + ".dll";
#else
    return std::string("lib") + stem + ".so";
#endif
}


/* Standalone (Recipe-free) metric host: the loader/validate path must be reusable without any
 * Recipe/station JSON. Only the typed U16 batch input and named map/scalar outputs are in scope;
 * everything else must be rejected explicitly rather than approximated. */
void testMetricHostNoRecipe(const fs::path &srcPluginDir, const fs::path &meanPlugin)
{
    char err[1024]{};
    const std::string meanPath = utf8(meanPlugin);
    IRMetricHostOptions openOptions{static_cast<int32_t>(sizeof(IRMetricHostOptions)),
                                    meanPath.c_str()};
    IRMetricHost *host = nullptr;
    CHECK(IR_MetricHostOpen(&openOptions, &host, err, sizeof err) == IR_OK);
    CHECK(host != nullptr);

    uint16_t pixels[2 * 2 * 2] = {0, 1, 2, 3, 4, 5, 6, 7};
    IRFrameStamp stamps[2]{};
    stamps[0].sequence = 1;
    stamps[1].sequence = 2;
    auto makeInput = [&stamps](IRMetricHostInput &input, int32_t kind, int32_t dataType, void *data,
                               uint64_t bytes, int32_t frames) {
        input = IRMetricHostInput{};
        input.struct_size = static_cast<int32_t>(sizeof(IRMetricHostInput));
        input.io_key = "frames";
        input.view.slot_kind = kind;
        input.view.array = IRArrayView{data, bytes, dataType, 2, 2, frames};
        input.view.valid_bits = 16;
        input.view.stamps = stamps;
        input.stamp_capacity = frames;
    };
    auto makeRun = [](IRMetricHostInput *input, uint32_t inputs, IRMetricHostMap *maps,
                      uint32_t mapCapacity, IRMetricHostScalar *scalars, uint32_t scalarCapacity) {
        IRMetricHostRunOptions run{};
        run.struct_size = static_cast<int32_t>(sizeof(IRMetricHostRunOptions));
        run.method_name = "plugin:example.mean_dn";
        run.params_json = "{}";
        run.geometry = IRGeometry{2, 2, 16};
        run.inputs = input;
        run.input_count = inputs;
        run.maps = maps;
        run.map_capacity = mapCapacity;
        run.scalars = scalars;
        run.scalar_capacity = scalarCapacity;
        return run;
    };

    IRMetricHostInput batch{};
    makeInput(batch, IR_PLUGIN_SLOT_BATCH, IR_TYPE_U16, pixels, sizeof pixels, 2);
    IRMetricHostScalar scalar{};
    scalar.io_key = ".mean_dn";
    scalar.value = 12345.0;
    IRMetricHostRunOptions run = makeRun(&batch, 1, nullptr, 0, &scalar, 1);
    IRMetricHostRunResult result{static_cast<int32_t>(sizeof(IRMetricHostRunResult)), 0, 0, 0};
    CHECK(IR_MetricHostRun(host, &run, &result, err, sizeof err) == IR_OK);
    CHECK(result.scalars_written == 1 && result.maps_written == 0 && result.bytes_used == 0);
    CHECK(std::abs(scalar.value - 3.5) < 1e-12);

    // Missing required input -> prepare rejects, nothing published.
    scalar.value = 12345.0;
    IRMetricHostRunOptions missing = makeRun(nullptr, 0, nullptr, 0, &scalar, 1);
    CHECK(IR_MetricHostRun(host, &missing, &result, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(result.scalars_written == 0 && scalar.value == 12345.0);

    // Unknown method -> bad argument, nothing published.
    IRMetricHostRunOptions unknown = run;
    unknown.method_name = "plugin:example.absent";
    CHECK(IR_MetricHostRun(host, &unknown, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    // Packed U32 RAW batch (20-bit codes above 65535) matches Recipe v2 and must not narrow.
    uint32_t wideCodes[2 * 2 * 2] = {70000, 100000, 200000, 0, 65537, 1048575, 300000, 1};
    IRMetricHostInput wide{};
    makeInput(wide, IR_PLUGIN_SLOT_BATCH, IR_TYPE_U32, wideCodes, sizeof wideCodes, 2);
    wide.view.valid_bits = 20;
    IRMetricHostRunOptions wideRun = makeRun(&wide, 1, nullptr, 0, &scalar, 1);
    wideRun.geometry.valid_bits = 20;
    scalar.value = 12345.0;
    CHECK(IR_MetricHostRun(host, &wideRun, &result, err, sizeof err) == IR_OK);
    CHECK(result.scalars_written == 1);
    double wideSum = 0.0;
    for (uint32_t code : wideCodes)
        wideSum += code;
    CHECK(std::abs(scalar.value - wideSum / 8.0) < 1e-9);

    // 20-bit codes with a U16 view must be rejected (element width still validated).
    IRMetricHostInput narrowed = batch;
    narrowed.view.valid_bits = 20;
    IRMetricHostRunOptions narrowedRun = makeRun(&narrowed, 1, nullptr, 0, &scalar, 1);
    CHECK(IR_MetricHostRun(host, &narrowedRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(result.scalars_written == 0);
    CHECK(std::abs(scalar.value - wideSum / 8.0) < 1e-9);

    // Re-running after a rejection on the same host must still work (no sticky failure state).
    CHECK(IR_MetricHostRun(host, &wideRun, &result, err, sizeof err) == IR_OK);

    // A double_map input is supported, but this view is malformed (frames/valid_bits/stamps).
    IRMetricHostInput mapInput{};
    makeInput(mapInput, IR_PLUGIN_SLOT_DOUBLE_MAP, IR_TYPE_F64, pixels, sizeof pixels, 1);
    IRMetricHostRunOptions mapRun = makeRun(&mapInput, 1, nullptr, 0, &scalar, 1);
    CHECK(IR_MetricHostRun(host, &mapRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    // Synchronous cancel -> IR_CANCELLED and caller buffers untouched.
    scalar.value = 12345.0;
    IRMetricHostRunOptions cancelled = run;
    cancelled.is_cancelled = [](void *) -> int32_t { return 1; };
    CHECK(IR_MetricHostRun(host, &cancelled, &result, err, sizeof err) == IR_CANCELLED);
    CHECK(result.scalars_written == 0 && scalar.value == 12345.0);

    IR_MetricHostClose(host);
    IR_MetricHostClose(nullptr);

    // Map output + budget: use the existing good test plugin (U16 batch -> span map + scalars).
    const std::string goodPath = utf8(srcPluginDir / pluginFilename("ir_test_plugin_good"));
    IRMetricHostOptions goodOptions{static_cast<int32_t>(sizeof(IRMetricHostOptions)),
                                    goodPath.c_str()};
    IRMetricHost *goodHost = nullptr;
    CHECK(IR_MetricHostOpen(&goodOptions, &goodHost, err, sizeof err) == IR_OK);
    IRMetricHostInput goodBatch{};
    makeInput(goodBatch, IR_PLUGIN_SLOT_BATCH, IR_TYPE_U16, pixels, sizeof pixels, 2);
    double spanMap[4] = {999.0, 999.0, 999.0, 999.0};
    IRMetricHostMap spanOut{"span_map", spanMap, 2, 2, sizeof spanMap};
    IRMetricHostScalar spanScalars[3] = {{".min_dn", "DN", 12345.0},
                                         {".max_dn", "DN", 12345.0},
                                         {".span_dn", "DN", 12345.0}};
    IRMetricHostRunOptions spanRun = makeRun(&goodBatch, 1, &spanOut, 1, spanScalars, 3);
    spanRun.method_name = "plugin:test.pixel_span";
    CHECK(IR_MetricHostRun(goodHost, &spanRun, &result, err, sizeof err) == IR_OK);
    CHECK(result.maps_written == 1 && result.scalars_written == 3);
    CHECK(result.bytes_used == 4 * sizeof(double));
    CHECK(spanMap[0] == 4.0 && spanMap[1] == 4.0 && spanMap[2] == 4.0 && spanMap[3] == 4.0);
    CHECK(spanScalars[0].value == 0.0 && spanScalars[1].value == 7.0 && spanScalars[2].value == 7.0);

    // Budget rejection happens before execute: caller buffers keep their sentinels.
    double guarded[4] = {999.0, 999.0, 999.0, 999.0};
    IRMetricHostMap guardedOut{"span_map", guarded, 2, 2, sizeof guarded};
    IRMetricHostRunOptions budgetRun = spanRun;
    budgetRun.maps = &guardedOut;
    budgetRun.max_bytes = 8;
    CHECK(IR_MetricHostRun(goodHost, &budgetRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(result.maps_written == 0 && guarded[0] == 999.0 && guarded[3] == 999.0);

    // Caller buffer geometry must match what the plugin allocates.
    IRMetricHostMap wrongOut{"span_map", guarded, 3, 2, sizeof guarded};
    IRMetricHostRunOptions geometryRun = spanRun;
    geometryRun.maps = &wrongOut;
    CHECK(IR_MetricHostRun(goodHost, &geometryRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    IR_MetricHostClose(goodHost);
}

/* C ABI hard boundaries: exceptions must not cross the C boundary, counters must never report a
 * previous success, and every borrowed/caller buffer is validated before the plugin runs. */
void testMetricHostBoundaries(const fs::path &srcPluginDir, const fs::path &meanPlugin)
{
    char err[1024]{};
    const std::string meanPath = utf8(meanPlugin);

    // Open: a writable out_host is initialised even when the options are rejected.
    IRMetricHost *host = reinterpret_cast<IRMetricHost *>(0x1);
    IRMetricHostOptions badOptions{};
    badOptions.struct_size = 0;
    badOptions.plugin_utf8_path = meanPath.c_str();
    CHECK(IR_MetricHostOpen(&badOptions, &host, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(host == nullptr);

    IRMetricHostOptions options{static_cast<int32_t>(sizeof(IRMetricHostOptions)),
                                meanPath.c_str()};
    CHECK(IR_MetricHostOpen(&options, &host, err, sizeof err) == IR_OK);
    CHECK(host != nullptr);

    uint16_t pixels[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    IRFrameStamp stamps[2]{};
    stamps[1].sequence = 2;
    auto baseInput = [&]() {
        IRMetricHostInput input{};
        input.struct_size = static_cast<int32_t>(sizeof(IRMetricHostInput));
        input.io_key = "frames";
        input.view.slot_kind = IR_PLUGIN_SLOT_BATCH;
        input.view.array = IRArrayView{pixels, sizeof pixels, IR_TYPE_U16, 2, 2, 2};
        input.view.valid_bits = 16;
        input.view.stamps = stamps;
        input.stamp_capacity = 2;
        return input;
    };
    auto baseRun = [](IRMetricHostInput *input, IRMetricHostScalar *scalars) {
        IRMetricHostRunOptions run{};
        run.struct_size = static_cast<int32_t>(sizeof(IRMetricHostRunOptions));
        run.method_name = "plugin:example.mean_dn";
        run.params_json = "{}";
        run.geometry = IRGeometry{2, 2, 16};
        run.inputs = input;
        run.input_count = 1;
        run.scalars = scalars;
        run.scalar_capacity = 1;
        return run;
    };

    IRMetricHostInput input = baseInput();
    IRMetricHostScalar scalar{".mean_dn", "DN", 12345.0};
    IRMetricHostRunResult result{static_cast<int32_t>(sizeof(IRMetricHostRunResult)), 0, 0, 0};
    IRMetricHostRunOptions run = baseRun(&input, &scalar);
    CHECK(IR_MetricHostRun(host, &run, &result, err, sizeof err) == IR_OK);
    CHECK(result.scalars_written == 1);

    // Counters reset before every other error (no stale success reporting).
    IRMetricHostRunOptions empty = run;
    empty.method_name = "";
    CHECK(IR_MetricHostRun(host, &empty, &result, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(result.maps_written == 0 && result.scalars_written == 0 && result.bytes_used == 0);

    IRMetricHostRunOptions nullInputs = run;
    nullInputs.inputs = nullptr;
    nullInputs.input_count = 1;
    CHECK(IR_MetricHostRun(host, &nullInputs, &result, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(result.scalars_written == 0);

    IRMetricHostRunResult shortResult{0, 7, 7, 7};
    CHECK(IR_MetricHostRun(host, &run, &shortResult, err, sizeof err) == IR_BAD_ARGUMENT);

    // Unaligned U16 view.
    IRMetricHostInput unaligned = baseInput();
    unaligned.view.array.data = reinterpret_cast<uint16_t *>(reinterpret_cast<char *>(pixels) + 1);
    IRMetricHostRunOptions unalignedRun = baseRun(&unaligned, &scalar);
    CHECK(IR_MetricHostRun(host, &unalignedRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    // valid_bits outside 0..16.
    IRMetricHostInput wideBits = baseInput();
    wideBits.view.valid_bits = 17;
    IRMetricHostRunOptions wideBitsRun = baseRun(&wideBits, &scalar);
    CHECK(IR_MetricHostRun(host, &wideBitsRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    // U32-specific element checks: bit width ceiling is 32 and the element width is 4 bytes.
    uint32_t alignedU32[8] = {0};
    IRMetricHostInput validU32 = baseInput();
    validU32.view.array.data_type = IR_TYPE_U32;
    validU32.view.array.data = alignedU32;
    validU32.view.array.byte_size = sizeof alignedU32;
    validU32.view.valid_bits = 20;
    IRMetricHostInput u32Bits = validU32;
    u32Bits.view.valid_bits = 33;
    IRMetricHostRunOptions u32BitsRun = baseRun(&u32Bits, &scalar);
    CHECK(IR_MetricHostRun(host, &u32BitsRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    IRMetricHostInput u32Short = validU32;
    u32Short.view.array.byte_size -= 1;
    IRMetricHostRunOptions u32ShortRun = baseRun(&u32Short, &scalar);
    CHECK(IR_MetricHostRun(host, &u32ShortRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    IRMetricHostInput u32Misaligned = validU32;
    u32Misaligned.view.array.data = reinterpret_cast<const char *>(alignedU32) + 2;
    IRMetricHostRunOptions u32MisalignedRun = baseRun(&u32Misaligned, &scalar);
    CHECK(IR_MetricHostRun(host, &u32MisalignedRun, &result, err, sizeof err) ==
          IR_BAD_ARGUMENT);

    // Input view must match the run geometry.
    IRMetricHostInput wrongShape = baseInput();
    wrongShape.view.array.width = 3;
    IRMetricHostRunOptions wrongShapeRun = baseRun(&wrongShape, &scalar);
    CHECK(IR_MetricHostRun(host, &wrongShapeRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    // Stamps are borrowed and must be present with a typed capacity.
    IRMetricHostInput noStamps = baseInput();
    noStamps.view.stamps = nullptr;
    IRMetricHostRunOptions noStampsRun = baseRun(&noStamps, &scalar);
    CHECK(IR_MetricHostRun(host, &noStampsRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);
    IRMetricHostInput shortStamps = baseInput();
    shortStamps.stamp_capacity = 1;
    IRMetricHostRunOptions shortStampsRun = baseRun(&shortStamps, &scalar);
    CHECK(IR_MetricHostRun(host, &shortStampsRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    // Batch inputs must not smuggle opaque data.
    IRMetricHostInput opaque = baseInput();
    opaque.view.opaque_data = pixels;
    IRMetricHostRunOptions opaqueRun = baseRun(&opaque, &scalar);
    CHECK(IR_MetricHostRun(host, &opaqueRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    // Cancel is checked before prepare: nothing published, counters stay zero.
    scalar.value = 12345.0;
    IRMetricHostRunOptions cancelled = run;
    cancelled.is_cancelled = [](void *ctx) -> int32_t {
        auto *calls = static_cast<int *>(ctx);
        ++*calls;
        return 1;
    };
    int cancelCalls = 0;
    cancelled.cancel_ctx = &cancelCalls;
    CHECK(IR_MetricHostRun(host, &cancelled, &result, err, sizeof err) == IR_CANCELLED);
    CHECK(cancelCalls == 1 && result.scalars_written == 0 && scalar.value == 12345.0);

    // The first poll is before prepare. The second is made from inside the v2 plugin.
    cancelCalls = 0;
    cancelled.is_cancelled = [](void *ctx) -> int32_t {
        if (++*static_cast<int *>(ctx) == 2)
            throw std::runtime_error("cancel probe failure");
        return 0;
    };
    CHECK(IR_MetricHostRun(host, &cancelled, &result, err, sizeof err) == IR_COMPUTATION_FAILED);
    CHECK(cancelCalls == 2 && result.scalars_written == 0 && scalar.value == 12345.0);

    IR_MetricHostClose(host);

    // Aliasing / alignment on map outputs, and exception containment, use the good test plugin.
    const std::string goodPath = utf8(srcPluginDir / pluginFilename("ir_test_plugin_good"));
    IRMetricHostOptions goodOptions{static_cast<int32_t>(sizeof(IRMetricHostOptions)),
                                    goodPath.c_str()};
    IRMetricHost *goodHost = nullptr;
    CHECK(IR_MetricHostOpen(&goodOptions, &goodHost, err, sizeof err) == IR_OK);

    double backing[4] = {0.0, 0.0, 0.0, 0.0};
    IRMetricHostInput overlapping = baseInput();
    overlapping.view.array.data = reinterpret_cast<uint16_t *>(backing);
    overlapping.view.array.byte_size = sizeof(uint16_t) * 4;
    overlapping.view.array.frames = 1;
    overlapping.stamp_capacity = 1;
    IRMetricHostMap aliasMap{"span_map", backing, 2, 2, sizeof backing};
    IRMetricHostScalar spanScalars[3] = {{".min_dn", "DN", 0.0},
                                         {".max_dn", "DN", 0.0},
                                         {".span_dn", "DN", 0.0}};
    IRMetricHostRunOptions aliasRun = baseRun(&overlapping, spanScalars);
    aliasRun.method_name = "plugin:test.pixel_span";
    aliasRun.scalar_capacity = 3;
    aliasRun.maps = &aliasMap;
    aliasRun.map_capacity = 1;
    CHECK(IR_MetricHostRun(goodHost, &aliasRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    double unalignedMap[4] = {0.0, 0.0, 0.0, 0.0};
    IRMetricHostMap misaligned{"span_map",
                               reinterpret_cast<double *>(
                                   reinterpret_cast<char *>(unalignedMap) + 1),
                               2, 2, sizeof unalignedMap};
    IRMetricHostInput plain = baseInput();
    IRMetricHostRunOptions misalignedRun = baseRun(&plain, spanScalars);
    misalignedRun.method_name = "plugin:test.pixel_span";
    misalignedRun.scalar_capacity = 3;
    misalignedRun.maps = &misaligned;
    misalignedRun.map_capacity = 1;
    CHECK(IR_MetricHostRun(goodHost, &misalignedRun, &result, err, sizeof err) ==
          IR_BAD_ARGUMENT);

    // Two bound maps: shared data is rejected (zero publish) and the total budget is checked
    // before execute, not per allocation.
    double shared[4] = {999.0, 999.0, 999.0, 999.0};
    IRMetricHostMap sharedA{"a_map", shared, 2, 2, sizeof shared};
    IRMetricHostMap sharedB{"b_map", shared, 2, 2, sizeof shared};
    IRMetricHostScalar sumScalar{".sum", "DN", 12345.0};
    IRMetricHostRunOptions twoMaps = baseRun(&plain, &sumScalar);
    twoMaps.method_name = "plugin:test.two_maps";
    IRMetricHostMap sharedMaps[2] = {sharedA, sharedB};
    twoMaps.maps = sharedMaps;
    twoMaps.map_capacity = 2;
    CHECK(IR_MetricHostRun(goodHost, &twoMaps, &result, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(result.maps_written == 0 && result.scalars_written == 0 &&
          shared[0] == 999.0 && sumScalar.value == 12345.0);

    double mapA[4] = {999.0, 999.0, 999.0, 999.0};
    double mapB[4] = {999.0, 999.0, 999.0, 999.0};
    IRMetricHostMap separate[2] = {{"a_map", mapA, 2, 2, sizeof mapA},
                                   {"b_map", mapB, 2, 2, sizeof mapB}};
    IRMetricHostRunOptions budgeted = twoMaps;
    budgeted.maps = separate;
    budgeted.max_bytes = 40; // two 2x2 maps need 64 bytes in total
    CHECK(IR_MetricHostRun(goodHost, &budgeted, &result, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(result.maps_written == 0 && mapA[0] == 999.0 && mapB[0] == 999.0 &&
          sumScalar.value == 12345.0);

    // A capacity smaller than width*height*8 is rejected before execute.
    IRMetricHostMap shortCapacity{"b_map", mapB, 2, 2, sizeof(double) * 3};
    IRMetricHostRunOptions shortCapacityRun = twoMaps;
    shortCapacityRun.maps = &shortCapacity;
    shortCapacityRun.map_capacity = 1;
    CHECK(IR_MetricHostRun(goodHost, &shortCapacityRun, &result, err, sizeof err) ==
          IR_BAD_ARGUMENT);

    // ``unit`` is only an optional caller expectation; a mismatch is rejected.
    sumScalar.value = 12345.0;
    IRMetricHostScalar wrongUnit{".sum", "mV", 12345.0};
    IRMetricHostRunOptions wrongUnitRun = twoMaps;
    wrongUnitRun.scalars = &wrongUnit;
    CHECK(IR_MetricHostRun(goodHost, &wrongUnitRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    budgeted.max_bytes = 64;
    CHECK(IR_MetricHostRun(goodHost, &budgeted, &result, err, sizeof err) == IR_OK);
    CHECK(result.maps_written == 2 && result.scalars_written == 1 &&
          result.bytes_used == 64);
    CHECK(mapA[0] == 0.0 && mapB[0] == 0.0 && mapA[3] == 3.0 && mapB[3] == 6.0);
    CHECK(sumScalar.value == 18.0); // sum over i = 0..3 of (i + 2i)

    // A plugin that throws a C++ exception must be contained by the C boundary.
    IRMetricHostScalar throwScalar{".value", "count", 0.0};
    IRMetricHostRunOptions throwing = baseRun(&plain, &throwScalar);
    throwing.method_name = "plugin:test.throw_cxx";
    throwing.scalar_capacity = 1;
    CHECK(IR_MetricHostRun(goodHost, &throwing, &result, err, sizeof err) ==
          IR_COMPUTATION_FAILED);
    CHECK(result.maps_written == 0 && result.scalars_written == 0);

    IR_MetricHostClose(goodHost);
}

/* Derived (double_map / byte_mask) borrowed inputs and named byte-mask outputs, in one call:
 * map+mask in, map+mask+scalar out. Mirrors Recipe v2's slot semantics (frames=1, no bits/stamps). */
void testMetricHostDerivedIo(const fs::path &srcPluginDir)
{
    char err[1024]{};
    const std::string goodPath = utf8(srcPluginDir / pluginFilename("ir_test_plugin_good"));
    IRMetricHostOptions options{static_cast<int32_t>(sizeof(IRMetricHostOptions)),
                                goodPath.c_str()};
    IRMetricHost *host = nullptr;
    CHECK(IR_MetricHostOpen(&options, &host, err, sizeof err) == IR_OK);

    double inMap[4] = {1.0, 2.0, 3.0, 4.0};
    uint8_t inMask[4] = {1, 0, 1, 0};
    IRMetricHostInput inputs[2]{};
    inputs[0].struct_size = static_cast<int32_t>(sizeof(IRMetricHostInput));
    inputs[0].io_key = "in_map";
    inputs[0].view.slot_kind = IR_PLUGIN_SLOT_DOUBLE_MAP;
    inputs[0].view.array = IRArrayView{inMap, sizeof inMap, IR_TYPE_F64, 2, 2, 1};
    inputs[1].struct_size = static_cast<int32_t>(sizeof(IRMetricHostInput));
    inputs[1].io_key = "in_mask";
    inputs[1].view.slot_kind = IR_PLUGIN_SLOT_BYTE_MASK;
    inputs[1].view.array = IRArrayView{inMask, sizeof inMask, IR_TYPE_U8, 2, 2, 1};

    double outMapData[4] = {999.0, 999.0, 999.0, 999.0};
    uint8_t outMaskData[4] = {9, 9, 9, 9};
    IRMetricHostMap outMap{"out_map", outMapData, 2, 2, sizeof outMapData};
    IRMetricHostMask outMask{"out_mask", outMaskData, 2, 2, sizeof outMaskData};
    IRMetricHostScalar sum{".sum", "DN", 12345.0};
    IRMetricHostRunOptions run{};
    run.struct_size = static_cast<int32_t>(sizeof(IRMetricHostRunOptions));
    run.method_name = "plugin:test.mixed_io";
    run.params_json = "{}";
    run.geometry = IRGeometry{2, 2, 0};
    run.inputs = inputs;
    run.input_count = 2;
    run.maps = &outMap;
    run.map_capacity = 1;
    run.masks = &outMask;
    run.mask_capacity = 1;
    run.scalars = &sum;
    run.scalar_capacity = 1;
    IRMetricHostRunResult result{static_cast<int32_t>(sizeof(IRMetricHostRunResult)), 0, 0, 0, 0};

    CHECK(IR_MetricHostRun(host, &run, &result, err, sizeof err) == IR_OK);
    CHECK(result.maps_written == 1 && result.masks_written == 1 && result.scalars_written == 1);
    CHECK(result.bytes_used == 4 * sizeof(double) + 4);
    CHECK(outMapData[0] == 12.0 && outMapData[1] == 4.0 && outMapData[2] == 16.0 &&
          outMapData[3] == 8.0);
    CHECK(outMaskData[0] == 1 && outMaskData[1] == 0 && outMaskData[2] == 1 &&
          outMaskData[3] == 0);
    CHECK(sum.value == 40.0);

    // Total budget covers map + mask and is checked before execute (sentinels stay).
    IRMetricHostRunOptions budget = run;
    budget.max_bytes = 35;
    result = IRMetricHostRunResult{static_cast<int32_t>(sizeof(IRMetricHostRunResult)), 0, 0, 0, 0};
    sum.value = 12345.0;
    for (double &v : outMapData) v = 999.0;
    for (uint8_t &v : outMaskData) v = 9;
    CHECK(IR_MetricHostRun(host, &budget, &result, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(result.maps_written == 0 && result.masks_written == 0 && result.scalars_written == 0);
    CHECK(outMapData[0] == 999.0 && outMaskData[0] == 9 && sum.value == 12345.0);

    // Mask capacity is validated before execute.
    IRMetricHostMask shortMask{"out_mask", outMaskData, 2, 2, 3};
    IRMetricHostRunOptions shortMaskRun = run;
    shortMaskRun.masks = &shortMask;
    CHECK(IR_MetricHostRun(host, &shortMaskRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    // Mask and map outputs sharing one memory range are rejected (no interleaved publish).
    IRMetricHostMask aliased{"out_mask", reinterpret_cast<uint8_t *>(outMapData), 2, 2,
                             sizeof outMapData};
    IRMetricHostRunOptions aliasedRun = run;
    aliasedRun.masks = &aliased;
    CHECK(IR_MetricHostRun(host, &aliasedRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    // The same double_map input contract already works with the existing map_add plugin.
    double mapIn2[4] = {1.0, 2.0, 3.0, 4.0};
    IRMetricHostInput mapOnly{};
    mapOnly.struct_size = static_cast<int32_t>(sizeof(IRMetricHostInput));
    mapOnly.io_key = "in_map";
    mapOnly.view.slot_kind = IR_PLUGIN_SLOT_DOUBLE_MAP;
    mapOnly.view.array = IRArrayView{mapIn2, sizeof mapIn2, IR_TYPE_F64, 2, 2, 1};
    double mapAddOut[4] = {999.0, 999.0, 999.0, 999.0};
    IRMetricHostMap mapAddBuffer{"out_map", mapAddOut, 2, 2, sizeof mapAddOut};
    IRMetricHostScalar meanOut{".mean_out", "DN", 12345.0};
    IRMetricHostRunOptions mapAdd{};
    mapAdd.struct_size = static_cast<int32_t>(sizeof(IRMetricHostRunOptions));
    mapAdd.method_name = "plugin:test.map_add";
    mapAdd.params_json = "{}";
    mapAdd.geometry = IRGeometry{2, 2, 0};
    mapAdd.inputs = &mapOnly;
    mapAdd.input_count = 1;
    mapAdd.maps = &mapAddBuffer;
    mapAdd.map_capacity = 1;
    mapAdd.scalars = &meanOut;
    mapAdd.scalar_capacity = 1;
    // Derived maps can have their own geometry, as in the existing Recipe adapter.
    mapAdd.geometry = IRGeometry{4, 4, 16};
    CHECK(IR_MetricHostRun(host, &mapAdd, &result, err, sizeof err) == IR_OK);
    CHECK(mapAddOut[0] == 11.0 && mapAddOut[3] == 14.0);
    CHECK(std::abs(meanOut.value - 12.5) < 1e-12);

    IR_MetricHostClose(host);
}

/* Drift-context input: only the exact v2 shape (const IRGjbDriftContext via opaque_data/size with
 * an empty array/stamps/valid_bits view) is accepted; the borrowed bytes are read-only and must not
 * be overwritten by any output. */
void testMetricHostDriftContext(const fs::path &srcPluginDir)
{
    char err[1024]{};
    const std::string goodPath = utf8(srcPluginDir / pluginFilename("ir_test_plugin_good"));
    IRMetricHostOptions options{static_cast<int32_t>(sizeof(IRMetricHostOptions)),
                                goodPath.c_str()};
    IRMetricHost *host = nullptr;
    CHECK(IR_MetricHostOpen(&options, &host, err, sizeof err) == IR_OK);

    IRGjbDriftContext context{};
    context.volts_per_count = 0.5;
    context.burst_frame_count = 7;
    context.noise_subtract_mode = 1;
    context.noise_subtract_factor = 2.5;

    IRMetricHostInput ctxInput{};
    ctxInput.struct_size = static_cast<int32_t>(sizeof(IRMetricHostInput));
    ctxInput.io_key = "ctx";
    ctxInput.view.slot_kind = IR_PLUGIN_SLOT_DRIFT_CONTEXT;
    ctxInput.view.opaque_data = &context;
    ctxInput.view.opaque_byte_size = sizeof context;

    double outMap[4] = {999.0, 999.0, 999.0, 999.0};
    IRMetricHostMap outMapBuffer{"out_map", outMap, 2, 2, sizeof outMap};
    IRMetricHostScalar scalars[2] = {{".volts_per_count", "V/count", 12345.0},
                                     {".burst_frames", "count", 12345.0}};
    IRMetricHostRunOptions run{};
    run.struct_size = static_cast<int32_t>(sizeof(IRMetricHostRunOptions));
    run.method_name = "plugin:test.drift_io";
    run.params_json = "{}";
    run.geometry = IRGeometry{2, 2, 0};
    run.inputs = &ctxInput;
    run.input_count = 1;
    run.maps = &outMapBuffer;
    run.map_capacity = 1;
    run.scalars = scalars;
    run.scalar_capacity = 2;
    IRMetricHostRunResult result{static_cast<int32_t>(sizeof(IRMetricHostRunResult)), 0, 0, 0, 0};

    CHECK(IR_MetricHostRun(host, &run, &result, err, sizeof err) == IR_OK);
    CHECK(result.maps_written == 1 && result.masks_written == 0 && result.scalars_written == 2);
    CHECK(outMap[0] == 0.0 && outMap[1] == 0.5 && outMap[2] == 1.0 && outMap[3] == 1.5);
    CHECK(scalars[0].value == 0.5 && scalars[1].value == 7.0);

    // Wrong opaque size -> rejected before execute, nothing published.
    for (double &v : outMap) v = 999.0;
    scalars[0].value = 12345.0;
    IRMetricHostInput shortCtx = ctxInput;
    shortCtx.view.opaque_byte_size = sizeof(context) - 1;
    IRMetricHostRunOptions shortRun = run;
    shortRun.inputs = &shortCtx;
    CHECK(IR_MetricHostRun(host, &shortRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(result.maps_written == 0 && result.scalars_written == 0);
    CHECK(outMap[0] == 999.0 && scalars[0].value == 12345.0);

    // Array/stamps shape leaking into a drift-context slot is rejected (type mismatch).
    IRMetricHostInput arrayCtx = ctxInput;
    arrayCtx.view.array.data = &context;
    arrayCtx.view.array.byte_size = sizeof context;
    IRMetricHostRunOptions arrayRun = run;
    arrayRun.inputs = &arrayCtx;
    CHECK(IR_MetricHostRun(host, &arrayRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);

    // Output must not overwrite the borrowed context bytes.
    IRMetricHostMap aliased{"out_map", reinterpret_cast<double *>(&context), 2, 2,
                            sizeof context};
    IRMetricHostRunOptions aliasRun = run;
    aliasRun.maps = &aliased;
    CHECK(IR_MetricHostRun(host, &aliasRun, &result, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(context.volts_per_count == 0.5 && context.burst_frame_count == 7);

    // Re-running after the rejections still works (no sticky state, no partial publish).
    for (double &v : outMap) v = 999.0;
    scalars[0].value = 12345.0;
    CHECK(IR_MetricHostRun(host, &run, &result, err, sizeof err) == IR_OK);
    CHECK(outMap[1] == 0.5 && scalars[0].value == 0.5);

    IR_MetricHostClose(host);
}

/* Host contract gaps that Recipe's plugin_abi test used to cover implicitly:
 * single-library UTF-8 path loading, optional slots, and callback-failure precedence over a
 * plugin that still reports success. */
void testMetricHostContractGaps(const fs::path &srcPluginDir, const fs::path &meanPlugin)
{
    char err[1024]{};
    TempDirGuard root("\xE6\xB5\x8B\xE8\xAF\x95 \xE5\xAE\xBF\xE4\xB8\xBB \xE7\x9B\xAE\xE5\xBD\x95");
    const fs::path cjkDir = root.path() / fromUtf8("\xE5\x8D\x95\xE5\xBA\x93 \xE6\x8F\x92\xE4\xBB\xB6");
    fs::create_directories(cjkDir);
    const fs::path copiedMean = cjkDir / meanPlugin.filename();
    fs::copy_file(meanPlugin, copiedMean, fs::copy_options::overwrite_existing);

    // 1) Explicit single-library load through a UTF-8 path with spaces and CJK. The UTF-8
    // string outlives IR_MetricHostOpen(): a temporary would dangle once the full expression ends.
    const std::string copiedMeanUtf8 = utf8(copiedMean);
    IRMetricHostOptions options{static_cast<int32_t>(sizeof(IRMetricHostOptions)),
                                copiedMeanUtf8.c_str()};
    IRMetricHost *host = nullptr;
    const int32_t cjkOpen = IR_MetricHostOpen(&options, &host, err, sizeof err);
    if (cjkOpen != IR_OK)
        std::cerr << "metric host open failed status=" << cjkOpen << " err=" << err
                  << " path=" << copiedMeanUtf8 << std::endl;
    CHECK(cjkOpen == IR_OK);
    uint16_t pixels[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    IRFrameStamp stamps[2]{};
    auto batchInput = [&](const char *key) {
        IRMetricHostInput input{};
        input.struct_size = static_cast<int32_t>(sizeof(IRMetricHostInput));
        input.io_key = key;
        input.view.slot_kind = IR_PLUGIN_SLOT_BATCH;
        input.view.array = IRArrayView{pixels, sizeof pixels, IR_TYPE_U16, 2, 2, 2};
        input.view.valid_bits = 16;
        input.view.stamps = stamps;
        input.stamp_capacity = 2;
        return input;
    };
    IRMetricHostInput meanInput = batchInput("frames");
    IRMetricHostScalar mean{".mean_dn", "DN", 12345.0};
    IRMetricHostRunOptions meanRun{};
    meanRun.struct_size = static_cast<int32_t>(sizeof(IRMetricHostRunOptions));
    meanRun.method_name = "plugin:example.mean_dn";
    meanRun.params_json = "{}";
    meanRun.geometry = IRGeometry{2, 2, 16};
    meanRun.inputs = &meanInput;
    meanRun.input_count = 1;
    meanRun.scalars = &mean;
    meanRun.scalar_capacity = 1;
    IRMetricHostRunResult result{static_cast<int32_t>(sizeof(IRMetricHostRunResult)), 0, 0, 0, 0};
    CHECK(IR_MetricHostRun(host, &meanRun, &result, err, sizeof err) == IR_OK);
    CHECK(std::abs(mean.value - 3.5) < 1e-12);
    IR_MetricHostClose(host);

    // 2) Optional input slot: absent is allowed, present is exposed via has_slot.
    const std::string goodPath = utf8(srcPluginDir / pluginFilename("ir_test_plugin_good"));
    IRMetricHostOptions goodOptions{static_cast<int32_t>(sizeof(IRMetricHostOptions)),
                                    goodPath.c_str()};
    CHECK(IR_MetricHostOpen(&goodOptions, &host, err, sizeof err) == IR_OK);
    IRMetricHostInput required = batchInput("frames");
    IRMetricHostScalar seen{".extra_seen", "count", 12345.0};
    IRMetricHostRunOptions optionalRun{};
    optionalRun.struct_size = static_cast<int32_t>(sizeof(IRMetricHostRunOptions));
    optionalRun.method_name = "plugin:test.optional_input";
    optionalRun.params_json = "{}";
    optionalRun.geometry = IRGeometry{2, 2, 16};
    optionalRun.inputs = &required;
    optionalRun.input_count = 1;
    optionalRun.scalars = &seen;
    optionalRun.scalar_capacity = 1;
    CHECK(IR_MetricHostRun(host, &optionalRun, &result, err, sizeof err) == IR_OK);
    CHECK(seen.value == 0.0);

    IRMetricHostInput both[2] = {batchInput("frames"), batchInput("extra")};
    IRMetricHostRunOptions optionalPresent = optionalRun;
    optionalPresent.inputs = both;
    optionalPresent.input_count = 2;
    CHECK(IR_MetricHostRun(host, &optionalPresent, &result, err, sizeof err) == IR_OK);
    CHECK(seen.value == 1.0);

    // 3) Callback failure wins over a plugin that ignores it and returns success.
    double outMapData[4] = {999.0, 999.0, 999.0, 999.0};
    IRMetricHostMap outMap{"out_map", outMapData, 2, 2, sizeof outMapData};
    IRMetricHostScalar dupScalar{".mean_out", "DN", 12345.0};
    IRMetricHostRunOptions duplicate{};
    duplicate.struct_size = static_cast<int32_t>(sizeof(IRMetricHostRunOptions));
    duplicate.method_name = "plugin:test.duplicate_alloc";
    duplicate.params_json = "{}";
    duplicate.geometry = IRGeometry{2, 2, 16};
    duplicate.inputs = &required;
    duplicate.input_count = 1;
    duplicate.maps = &outMap;
    duplicate.map_capacity = 1;
    duplicate.scalars = &dupScalar;
    duplicate.scalar_capacity = 1;
    CHECK(IR_MetricHostRun(host, &duplicate, &result, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(result.maps_written == 0 && result.scalars_written == 0);
    CHECK(outMapData[0] == 999.0 && dupScalar.value == 12345.0);

    IR_MetricHostClose(host);
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv)
#else
int main(int argc, char **argv)
#endif
{
    if (argc != 4) {
        std::cerr << "Usage: plugin_abi_test <plugin_build_dir> <analysis_library> <mean_plugin>\n";
        return 2;
    }

    try {
    const fs::path srcPluginDir(argv[1]);
    const fs::path srcGood = srcPluginDir / pluginFilename("ir_test_plugin_good");
    const fs::path srcBad = srcPluginDir / pluginFilename("ir_test_plugin_bad_abi");
    const fs::path srcDuplicate = srcPluginDir / pluginFilename("ir_test_plugin_duplicate");
    CHECK(fs::is_regular_file(srcGood));
    CHECK(fs::is_regular_file(srcBad));
    CHECK(fs::is_regular_file(srcDuplicate));
    const fs::path meanPlugin(argv[3]);
    CHECK(fs::is_regular_file(meanPlugin));
    testMetricHostNoRecipe(srcPluginDir, meanPlugin);
    testMetricHostBoundaries(srcPluginDir, meanPlugin);
    testMetricHostDerivedIo(srcPluginDir);
    testMetricHostDriftContext(srcPluginDir);
    testMetricHostContractGaps(srcPluginDir, meanPlugin);

    // Chinese + spaces directory to verify UTF-8 path handling across Windows & Linux.
    TempDirGuard root("\xE6\xB5\x8B\xE8\xAF\x95 \xE6\x8F\x92\xE4\xBB\xB6 \xE7\x9B\xAE\xE5\xBD\x95");
    const fs::path fixture = root.path() / "fixture";
    write2x2Fixture(fixture, 6);

    const fs::path goodPluginDir = root.path() / fromUtf8("\xE6\xAD\xA3\xE5\xB8\xB8 \xE6\x8F\x92\xE4\xBB\xB6");
    const fs::path badPluginDir = root.path() / fromUtf8("\xE5\xBC\x82\xE5\xB8\xB8 \xE6\x8F\x92\xE4\xBB\xB6");
    fs::create_directories(goodPluginDir);
    fs::create_directories(badPluginDir);
    const fs::path goodCopy = goodPluginDir / srcGood.filename();
    const fs::path badCopy = badPluginDir / srcBad.filename();
    fs::copy_file(srcGood, goodCopy, fs::copy_options::overwrite_existing);
    fs::copy_file(srcBad, badCopy, fs::copy_options::overwrite_existing);
    const fs::path analysisLibrary(argv[2]);
    const auto auxiliaryCopy = goodPluginDir / pluginFilename("ir_test_auxiliary");
    fs::copy_file(analysisLibrary, auxiliaryCopy);

    const Json stationGood{
        {"schemav", 1},
        {"acquisition", {
            {"backend", "raw_replay"},
            {"source", utf8(fixture)},
            {"valid_bits", 16},
            {"queue_capacity", 16}
        }},
        {"plugins", Json::array({utf8(goodPluginDir)})}
    };
    const std::string stGood = stationGood.dump();

    const Json stationBad{
        {"schemav", 1},
        {"acquisition", {
            {"backend", "raw_replay"},
            {"source", utf8(fixture)},
            {"valid_bits", 16}
        }},
        {"plugins", Json::array({utf8(badCopy)})}
    };

    const Json stationNoPlugins{
        {"schemav", 1},
        {"acquisition", {
            {"backend", "raw_replay"},
            {"source", utf8(fixture)},
            {"valid_bits", 16}
        }}
    };

    char err[2048]{};

    // 1. ABI mismatch rejection
    const Json minPluginRecipe{
        {"schemav", 1},
        {"recipe_id", "bad-abi-check"},
        {"steps", Json::array({
            {{"id", "cap"}, {"type", "capture"}, {"frames", 2}, {"frame_timeout_ms", 0}},
            {{"id", "an"}, {"type", "analyze"}, {"method", "plugin:test.bad_abi"}, {"input", "cap"}}
        })}
    };
    CHECK(IR_CheckRecipeJson(stationBad.dump().c_str(), minPluginRecipe.dump().c_str(),
                             err, sizeof err) == IR_UNSUPPORTED);

    const Json duplicateStation{
        {"schemav", 1},
        {"acquisition", {
            {"backend", "raw_replay"},
            {"source", utf8(fixture)},
            {"valid_bits", 16}
        }},
        {"plugins", Json::array({utf8(srcDuplicate)})}
    };
    CHECK(IR_CheckRecipeJson(duplicateStation.dump().c_str(), minPluginRecipe.dump().c_str(),
                             err, sizeof err) == IR_BAD_ARGUMENT);
    if (std::string(err).find("Duplicate plugin method name") == std::string::npos)
        std::cerr << "duplicate plugin check error=" << err << '\n';
    CHECK(std::string(err).find("Duplicate plugin method name") != std::string::npos);

    // 2. Missing station.plugins rejection & preflight checks
    const Json goodPassRecipe{
        {"schemav", 1},
        {"recipe_id", "plugin-pixel-span-pass"},
        {"steps", Json::array({
            {{"id", "cap"}, {"type", "capture"}, {"frames", 2}, {"frame_timeout_ms", 0}, {"output", "b0"}},
            {{"id", "ps"}, {"type", "analyze"}, {"method", "plugin:test.pixel_span"},
             {"name", "span_step"}, {"input", "b0"},
             {"params", {{"min_frames", 2}, {"min_width", 2}}},
             {"outputs", {{"span_map", "smap"}}}},
            {{"id", "ms"}, {"type", "analyze"}, {"method", "map_summary"},
             {"name", "span_sum"}, {"input", "smap"}}
        })},
        {"limits", Json::array({
            {{"metric", "span_step.span_dn"}, {"operator", "max"}, {"value", 70.0}, {"unit", "DN"}},
            {{"metric", "span_sum.mean"}, {"operator", "min"}, {"value", 1.5}, {"unit", "DN"}}
        })}
    };
    CHECK(IR_CheckRecipeJson(stationNoPlugins.dump().c_str(), goodPassRecipe.dump().c_str(),
                             err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(IR_CheckRecipeJson(stGood.c_str(), goodPassRecipe.dump().c_str(),
                             err, sizeof err) == IR_OK);
#ifdef _WIN32
    CHECK(GetModuleHandleW(auxiliaryCopy.c_str()) != nullptr);
#endif
    auto stationWithExplicitAuxiliary = stationGood;
    stationWithExplicitAuxiliary["plugins"] = Json::array({utf8(auxiliaryCopy)});
    CHECK(IR_CheckRecipeJson(stationWithExplicitAuxiliary.dump().c_str(), goodPassRecipe.dump().c_str(),
                             err, sizeof err) == IR_UNSUPPORTED);
    CHECK(std::string(err).find("missing symbol") != std::string::npos);
    auto stationWithBadDirectory = stationBad;
    stationWithBadDirectory["plugins"] = Json::array({utf8(badPluginDir)});
    CHECK(IR_CheckRecipeJson(stationWithBadDirectory.dump().c_str(), minPluginRecipe.dump().c_str(),
                             err, sizeof err) == IR_UNSUPPORTED);

    // Unknown input field, wrong version, unit mismatch
    {
        Json badInput = goodPassRecipe;
        badInput["steps"][1]["inputs"] = {{"unknown_key", "b0"}};
        CHECK(IR_CheckRecipeJson(stGood.c_str(), badInput.dump().c_str(), err, sizeof err) == IR_BAD_ARGUMENT);

        Json badVer = goodPassRecipe;
        badVer["steps"][1]["version"] = 2;
        CHECK(IR_CheckRecipeJson(stGood.c_str(), badVer.dump().c_str(), err, sizeof err) == IR_BAD_ARGUMENT);

        Json badUnit = goodPassRecipe;
        badUnit["limits"][0]["unit"] = "mK";
        CHECK(IR_CheckRecipeJson(stGood.c_str(), badUnit.dump().c_str(), err, sizeof err) == IR_BAD_ARGUMENT);
    }

    // 3. End-to-end PASS + NG + plugin provenance + step_records
    const fs::path outPass = root.path() / "out_pass";
    IRRecipeResult rr{};
    const auto checkPreparationFailure = [&](const Json &station, const Json &recipe,
                                               const char *outputName, int32_t expectedStatus) {
        const auto output = root.path() / outputName;
        CHECK(IR_RunRecipeJson(station.dump().c_str(), recipe.dump().c_str(), utf8(output).c_str(),
                               nullptr, &rr, err, sizeof err) == expectedStatus);
        CHECK(rr.failed_stage == IR_RECIPE_STAGE_VALIDATE && rr.completed_frames == 0);
        const auto diagnostic = Json::parse(readText(output / "result.json"));
        CHECK(diagnostic.at("run_status") == "ERROR");
        CHECK(diagnostic.at("error_code") == expectedStatus);
        CHECK(diagnostic.at("failed_stage") == IR_RECIPE_STAGE_VALIDATE);
    };
    checkPreparationFailure(stationBad, minPluginRecipe, "out_load_fail", IR_UNSUPPORTED);
    Json rejectedParams = goodPassRecipe;
    rejectedParams["steps"][1]["params"]["min_frames"] = 0;
    checkPreparationFailure(stationGood, rejectedParams, "out_prepare_fail", IR_BAD_ARGUMENT);

    const int32_t runStatus = IR_RunRecipeJson(stGood.c_str(), goodPassRecipe.dump().c_str(), utf8(outPass).c_str(), nullptr, &rr, err, sizeof err);
    if (runStatus != IR_OK)
        std::cerr << "good plugin recipe run failed status=" << runStatus << " error=" << err << '\n';
    CHECK(runStatus == IR_OK);
    if (runStatus != IR_OK)
        return 1;
    CHECK(rr.cleanup_status == IR_OK && rr.completed_frames == 2);
    const Json recPass = Json::parse(readText(outPass / "result.json"));
    CHECK(recPass.at("run_status") == "PASS");
    CHECK(std::abs(recPass.at("metrics").at("span_step.min_dn").at("value").get<double>() - 20.0) < 1e-12);
    CHECK(std::abs(recPass.at("metrics").at("span_step.max_dn").at("value").get<double>() - 82.0) < 1e-12);
    CHECK(std::abs(recPass.at("metrics").at("span_step.span_dn").at("value").get<double>() - 62.0) < 1e-12);
    CHECK(std::abs(recPass.at("metrics").at("span_sum.mean").at("value").get<double>() - 2.0) < 1e-12);
    const auto &mSpan = recPass.at("metrics").at("span_step.span_dn");
    CHECK(mSpan.at("plugin_id") == "ir.test.suite");
    CHECK(mSpan.at("plugin_file") == pluginFilename("ir_test_plugin_good"));
    CHECK(!mSpan.contains("plugin_sha256"));
    CHECK(!mSpan.contains("library_path"));
    CHECK(recPass.at("step_records").size() == 3);

    // U32 replay must reach the real plugin bridge without narrowing its pixels.
    const fs::path u32Fixture = root.path() / "fixture_u32";
    writeU32Fixture(u32Fixture);
    Json stationU32 = stationGood;
    stationU32["acquisition"]["source"] = utf8(u32Fixture);
    stationU32["acquisition"]["valid_bits"] = 20;
    const Json recipeU32{
        {"schemav", 1},
        {"recipe_id", "plugin-u32-replay"},
        {"steps", Json::array({
            {{"id", "cap"}, {"type", "capture"}, {"frames", 2},
             {"frame_timeout_ms", 0}, {"output", "u32_batch"}},
            {{"id", "span"}, {"type", "analyze"}, {"method", "plugin:test.pixel_span"},
             {"name", "u32_span"}, {"input", "u32_batch"},
             {"params", {{"min_frames", 2}, {"min_width", 2}}}}
        })}
    };
    CHECK(IR_CheckRecipeJson(stationU32.dump().c_str(), recipeU32.dump().c_str(),
                             err, sizeof err) == IR_OK);
    const fs::path outU32 = root.path() / "out_u32";
    const auto u32Status = IR_RunRecipeJson(stationU32.dump().c_str(), recipeU32.dump().c_str(),
        utf8(outU32).c_str(), nullptr, &rr, err, sizeof err);
    if (u32Status != IR_OK)
        std::cerr << "U32 plugin recipe failed status=" << u32Status << " error=" << err << '\n';
    CHECK(u32Status == IR_OK);
    if (u32Status != IR_OK)
        return 1;
    const Json recU32 = Json::parse(readText(outU32 / "result.json"));
    CHECK(recU32.at("data_type") == "U32");
    CHECK(recU32.at("valid_bits") == 20);
    CHECK(std::abs(recU32.at("metrics").at("u32_span.min_dn").at("value").get<double>() - 70000.0) < 1e-12);
    CHECK(std::abs(recU32.at("metrics").at("u32_span.max_dn").at("value").get<double>() - 73002.0) < 1e-12);
    CHECK(std::abs(recU32.at("metrics").at("u32_span.span_dn").at("value").get<double>() - 3002.0) < 1e-12);

    Json ngRecipe = goodPassRecipe;
    ngRecipe["limits"][0]["value"] = 50.0;
    const fs::path outNg = root.path() / "out_ng";
    CHECK(IR_RunRecipeJson(stGood.c_str(), ngRecipe.dump().c_str(), utf8(outNg).c_str(), nullptr, &rr, err, sizeof err) == IR_OK);
    CHECK(Json::parse(readText(outNg / "result.json")).at("run_status") == "NG");

    // 4. repeat_burst reuses its output slot under a tight memory budget.
    // sizeof(IRFrameStamp) == 40: 2x2x2 batch = 8*2 + 2*40 = 96 B; queue(2) = 4*8 + 2*40 = 112 B;
    // span_map = 4*8 = 32 B. The capture batch and output map fit within 240 B.
    Json tightStation = stationGood;
    tightStation["acquisition"]["queue_capacity"] = 2;
    tightStation["acquisition"]["max_inflight_bytes"] = 240;
    const Json burstRecipe{
        {"schemav", 1},
        {"recipe_id", "plugin-burst-overwrite"},
        {"steps", Json::array({
            {{"id", "lp"}, {"type", "repeat_burst"}, {"max_iterations", 3},
             {"record_metrics", Json::array({"p.span_dn"})},
             {"steps", Json::array({
                 {{"id", "c"}, {"type", "capture"}, {"frames", 2}, {"frame_timeout_ms", 0}, {"output", "b"}},
                 {{"id", "p"}, {"type", "analyze"}, {"method", "plugin:test.pixel_span"},
                  {"name", "p"}, {"input", "b"},
                  {"outputs", {{"span_map", "smap"}}}}
             })}}
        })}
    };
    const fs::path outBurst = root.path() / "out_burst";
    CHECK(IR_RunRecipeJson(tightStation.dump().c_str(), burstRecipe.dump().c_str(), utf8(outBurst).c_str(), nullptr, &rr, err, sizeof err) == IR_OK);
    CHECK(rr.completed_frames == 6);

    // One 5x1 output slot, with two captured frames and a queue of two.
    const fs::path resizeFixture = root.path() / "resize_fixture";
    fs::create_directories(resizeFixture);
    {
        const uint16_t pixels[]{10, 20, 30, 40, 50, 12, 22, 32, 42, 52};
        std::ofstream raw(resizeFixture / "frames.raw", std::ios::binary);
        raw.write(reinterpret_cast<const char *>(pixels), sizeof(pixels));
        std::ofstream csv(resizeFixture / "frames.csv", std::ios::binary);
        csv << "width,height,pixel_format\n5,1,RAW16_LE\n";
    }
    auto resizeStation = tightStation;
    resizeStation["acquisition"]["source"] = utf8(resizeFixture);
    const Json resizeCapture{{"id", "cap"}, {"type", "capture"}, {"frames", 2},
                             {"frame_timeout_ms", 0}, {"output", "b"}};
    const uint64_t captureBytes = (2 + 2 + 2) * 5 * sizeof(uint16_t) + 4 * sizeof(IRFrameStamp);
    const auto runResize = [&](const Json &recipe, uint64_t budget, const std::string &outputName) {
        resizeStation["acquisition"]["max_inflight_bytes"] = budget;
        return IR_RunRecipeJson(resizeStation.dump().c_str(), recipe.dump().c_str(),
            utf8(root.path() / outputName).c_str(), nullptr, &rr, err, sizeof err);
    };
    for (const bool useMask : {false, true}) {
        const std::string key = useMask ? "span_mask" : "span_map";
        const auto resizeStep = [&](const char *id, int32_t width) -> Json {
            return {{"id", id}, {"type", "analyze"}, {"method", "plugin:test.pixel_span"},
                    {"input", "b"}, {"params", {{"out_width", width}}},
                    {"outputs", {{key, "resized"}}}};
        };
        const Json growth{{"recipe_id", "slot-growth"}, {"steps", Json::array({
            resizeCapture, resizeStep("first", 4), resizeStep("grow", 5)
        })}};
        const Json reuse{{"recipe_id", "slot-reuse"}, {"steps", Json::array({
            resizeCapture, resizeStep("first", 5), resizeStep("shrink", 2), resizeStep("restore", 5)
        })}};
        const uint64_t itemBytes = useMask ? sizeof(uint8_t) : sizeof(double);
        const uint64_t steadyBytes = captureBytes + 5 * itemBytes;
        const uint64_t growthPeak = steadyBytes + 4 * itemBytes;
        CHECK(runResize(growth, growthPeak - 1, key + "_grow_reject") == IR_BAD_ARGUMENT);
        CHECK(rr.failed_stage == IR_RECIPE_STAGE_ANALYZE && rr.failed_step_index == 2);
        CHECK(std::string(err).find("frame storage " + std::to_string(growthPeak)) != std::string::npos);
        CHECK(runResize(growth, growthPeak, key + "_grow_fit") == IR_OK);
        CHECK(runResize(reuse, steadyBytes, key + "_reuse_fit") == IR_OK);
    }

    // 4b. Heterogeneous output dimensions under the conservative 272 B preflight budget.
    const Json heteroRecipe{
        {"schemav", 1},
        {"recipe_id", "plugin-hetero-map-add"},
        {"steps", Json::array({
            {{"id", "c"}, {"type", "capture"}, {"frames", 2}, {"frame_timeout_ms", 0}, {"output", "b"}},
            {{"id", "ps"}, {"type", "analyze"}, {"method", "plugin:test.pixel_span"},
             {"input", "b"}, {"params", {{"out_width", 1}, {"out_height", 2}}},
             {"outputs", {{"span_map", "bm"}}}},
            {{"id", "add"}, {"type", "analyze"}, {"method", "plugin:test.map_add"},
             {"name", "add"}, {"inputs", {{"in_map", "bm"}}}, {"outputs", {{"out_map", "bm_out"}}}}
        })}
    };
    const fs::path outHetero = root.path() / "out_hetero";
    Json heteroStation = tightStation;
    // Preflight conservatively budgets each declared map at full frame geometry.
    heteroStation["acquisition"]["max_inflight_bytes"] = 272;
    const int32_t heteroStatus = IR_RunRecipeJson(heteroStation.dump().c_str(), heteroRecipe.dump().c_str(), utf8(outHetero).c_str(), nullptr, &rr, err, sizeof err);
    if (heteroStatus != IR_OK)
        std::cerr << "heterogeneous plugin recipe run failed status=" << heteroStatus << " error=" << err << '\n';
    CHECK(heteroStatus == IR_OK);
    if (heteroStatus != IR_OK)
        return 1;
    CHECK(std::abs(Json::parse(readText(outHetero / "result.json")).at("metrics").at("add.mean_out").at("value").get<double>() - 12.0) < 1e-12);

    // 5. Runtime over-budget plugin allocation inside execute() rejected at ANALYZE with IR_BAD_ARGUMENT
    Json tinyStation = stationGood;
    tinyStation["acquisition"]["queue_capacity"] = 2;
    tinyStation["acquisition"]["max_inflight_bytes"] = 272; // 112+96+64=272 passes PREPARE; 4x4 big_map2 (+128=368 > 272) rejected
    const Json overBudgetRecipe{
        {"schemav", 1},
        {"recipe_id", "plugin-over-budget"},
        {"steps", Json::array({
            {{"id", "c"}, {"type", "capture"}, {"frames", 2}, {"frame_timeout_ms", 0}, {"output", "b"}},
            {{"id", "ob"}, {"type", "analyze"}, {"method", "plugin:test.over_budget"},
             {"input", "b"}, {"outputs", {{"big_map", "bm"}, {"big_map2", "bm2"}}}}
        })}
    };
    const fs::path outBudget = root.path() / "out_budget";
    CHECK(IR_RunRecipeJson(tinyStation.dump().c_str(), overBudgetRecipe.dump().c_str(), utf8(outBudget).c_str(), nullptr, &rr, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(rr.failed_stage == IR_RECIPE_STAGE_ANALYZE);
    CHECK(rr.completed_frames == 2);
    CHECK(Json::parse(readText(outBudget / "result.json")).at("run_status") == "ERROR");

    // The plugin retains a 4x4 map, larger than the 2x2 preflight estimate.
    // Both standard metrics must count their two new mask slots before analysis.
    constexpr uint64_t maskPeak = (2 + 2 + 2) * 4 * sizeof(uint16_t) + 4 * sizeof(IRFrameStamp) +
        (4 + 16 + 3 * 4) * sizeof(double) + 2 * 4 * sizeof(uint8_t);
    for (const std::string method : {"gb_evaluate", "gjb_evaluate"}) {
        Json recipe = overBudgetRecipe;
        auto &steps = recipe["steps"];
        steps.push_back({
            {"id", "stats"}, {"type", "analyze"}, {"method", "frame_stats"},
            {"input", "b"}, {"outputs", {{"mean_map", "v1"}, {"std_map", "vn"}}}
        });
        steps.push_back({
            {"id", "hot"}, {"type", "analyze"}, {"method", "map_binary_op"},
            {"inputs", {{"a_map", "v1"}, {"b_map", "vn"}}},
            {"params", {{"op", "add"}}}, {"outputs", {{"out_map", "v2"}}}
        });
        Json evaluate{
            {"id", "evaluate"}, {"type", "analyze"}, {"method", method},
            {"inputs", {{"v1_map", "v1"}, {"v2_map", "v2"}, {"vn_map", "vn"}}},
            {"params", {{"t0_c", 20.0}, {"t1_c", 20.0}}},
            {"outputs", {{"valid_mask", "valid"}, {"total_bad_mask", "bad"}}}
        };
        steps.push_back(evaluate);
        const auto runMaskBudget = [&](uint64_t budget, const char *suffix) {
            auto station = tightStation;
            station["acquisition"]["max_inflight_bytes"] = budget;
            return IR_RunRecipeJson(station.dump().c_str(), recipe.dump().c_str(),
                utf8(root.path() / (method + suffix)).c_str(), nullptr, &rr, err, sizeof err);
        };
        // The math API would reject equal temperatures. The budget must reject it before that call.
        CHECK(runMaskBudget(maskPeak - 1, "_mask_reject") == IR_BAD_ARGUMENT);
        CHECK(rr.failed_stage == IR_RECIPE_STAGE_ANALYZE && rr.failed_step_index == 4);
        CHECK(std::string(err).find("frame storage " + std::to_string(maskPeak)) != std::string::npos);

        evaluate["params"]["t1_c"] = 25.0;
        steps.back() = evaluate;
        evaluate["id"] = "evaluate_reuse";
        steps.push_back(evaluate);
        const auto fitStatus = runMaskBudget(maskPeak, "_mask_fit");
        if (fitStatus != IR_OK)
            std::cerr << method << " mask budget run failed: " << err << '\n';
        CHECK(fitStatus == IR_OK);
    }

    // A plugin that ignores a failed repeated allocation still fails its execute() call.
    const Json duplicateAllocRecipe{
        {"schemav", 1},
        {"recipe_id", "plugin-duplicate-alloc"},
        {"steps", Json::array({
            {{"id", "cap"}, {"type", "capture"}, {"frames", 2}, {"frame_timeout_ms", 0}, {"output", "b0"}},
            {{"id", "dup"}, {"type", "analyze"}, {"method", "plugin:test.duplicate_alloc"},
             {"input", "b0"}, {"outputs", {{"map", "duplicate_map"}}}}
        })}
    };
    const fs::path outDuplicateAlloc = root.path() / "out_duplicate_alloc";
    CHECK(IR_RunRecipeJson(stGood.c_str(), duplicateAllocRecipe.dump().c_str(),
                           utf8(outDuplicateAlloc).c_str(), nullptr, &rr, err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(rr.failed_stage == IR_RECIPE_STAGE_ANALYZE);
    CHECK(std::string(err).find("already allocated") != std::string::npos);

    // 6. C++ exception isolation -> IR_COMPUTATION_FAILED
    const Json throwRecipe{
        {"schemav", 1},
        {"recipe_id", "plugin-throw-cxx"},
        {"steps", Json::array({
            {{"id", "c"}, {"type", "capture"}, {"frames", 2}, {"frame_timeout_ms", 0}, {"output", "b"}},
            {{"id", "th"}, {"type", "analyze"}, {"method", "plugin:test.throw_cxx"}, {"input", "b"}}
        })}
    };
    const fs::path outThrow = root.path() / "out_throw";
    CHECK(IR_RunRecipeJson(stGood.c_str(), throwRecipe.dump().c_str(), utf8(outThrow).c_str(), nullptr, &rr, err, sizeof err) == IR_COMPUTATION_FAILED);
    CHECK(rr.failed_stage == IR_RECIPE_STAGE_ANALYZE);
    CHECK(rr.failed_step_index == 1);
    CHECK(rr.cleanup_status == IR_OK);
    CHECK(std::string(err).find("intentional plugin C++ exception") != std::string::npos);

    // 7. Cross-thread IR_RequestStop cancellation via IR_RunRecipeJsonEx event callback
    const Json slowRecipe{
        {"schemav", 1},
        {"recipe_id", "plugin-slow-cancel"},
        {"steps", Json::array({
            {{"id", "c"}, {"type", "capture"}, {"frames", 2}, {"frame_timeout_ms", 0}, {"output", "b"}},
            {{"id", "sl"}, {"type", "analyze"}, {"method", "plugin:test.slow_cancel"}, {"input", "b"}}
        })}
    };
    struct CancelContext {
        std::atomic<bool> sawSlowStart{false};
        std::atomic<bool> sawSlowFailed{false};
        std::thread stopper;
    } cancelCtx;
    auto onStep = [](const IRRecipeStepEvent *ev, void *ud) {
        auto *c = static_cast<CancelContext *>(ud);
        if (!ev || !ev->step_id_utf8) return;
        if (std::string(ev->step_id_utf8) == "sl") {
            if (ev->event_kind == IR_STEP_EVENT_STARTED && !c->sawSlowStart.exchange(true)) {
                c->stopper = std::thread([] {
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                    IR_RequestStop();
                });
            } else if (ev->event_kind == IR_STEP_EVENT_FAILED && ev->status == IR_CANCELLED) {
                c->sawSlowFailed.store(true);
            }
        }
    };
    IRRecipeRunOptions opts{sizeof(IRRecipeRunOptions), 0, onStep, &cancelCtx};
    const fs::path outCancel = root.path() / "out_cancel";
    const int32_t cancelStatus = IR_RunRecipeJson(
        stGood.c_str(), slowRecipe.dump().c_str(), utf8(outCancel).c_str(),
        &opts, &rr, err, sizeof err);
    if (cancelCtx.stopper.joinable())
        cancelCtx.stopper.join();
    CHECK(cancelStatus == IR_CANCELLED);
    CHECK(rr.cleanup_status == IR_OK);
    CHECK(cancelCtx.sawSlowStart.load());
    CHECK(cancelCtx.sawSlowFailed.load());
    // The slow plugin also probes alloc_double_map/alloc_byte_mask after the stop flag is set; the
    // host gate must return IR_CANCELLED before validation/allocation, so the marker must be absent.
    CHECK(std::string(err).find("alloc cancel gate missing") == std::string::npos);
    const auto cancelResult = Json::parse(readText(outCancel / "result.json"));
    CHECK(cancelResult.at("run_status") == "CANCELLED");
    CHECK(cancelResult.dump().find("alloc cancel gate missing") == std::string::npos);

    // 8. Same-step input/output aliasing and duplicate output slot names are rejected.
    const Json aliasRecipe{
        {"schemav", 1},
        {"recipe_id", "plugin-alias-safe"},
        {"steps", Json::array({
            {{"id", "cap"}, {"type", "capture"}, {"frames", 2}, {"frame_timeout_ms", 0}, {"output", "b0"}},
            {{"id", "ps"}, {"type", "analyze"}, {"method", "plugin:test.pixel_span"},
             {"name", "ps"}, {"input", "b0"}, {"outputs", {{"span_map", "smap"}}}},
            {{"id", "add"}, {"type", "analyze"}, {"method", "plugin:test.map_add"},
             {"name", "add"}, {"inputs", {{"in_map", "smap"}}}, {"outputs", {{"out_map", "smap"}}}}
        })}
    };
    CHECK(IR_CheckRecipeJson(stGood.c_str(), aliasRecipe.dump().c_str(),
                             err, sizeof err) == IR_BAD_ARGUMENT);
    CHECK(std::string(err).find("aliases input") != std::string::npos);

    const Json dupOutputRecipe{
        {"schemav", 1},
        {"recipe_id", "plugin-dup-out"},
        {"steps", Json::array({
            {{"id", "cap"}, {"type", "capture"}, {"frames", 2}, {"frame_timeout_ms", 0}, {"output", "b0"}},
            {{"id", "ob"}, {"type", "analyze"}, {"method", "plugin:test.over_budget"},
             {"input", "b0"}, {"outputs", {{"big_map", "dup"}, {"big_map2", "dup"}}}}
        })}
    };
    CHECK(IR_CheckRecipeJson(stGood.c_str(), dupOutputRecipe.dump().c_str(),
                             err, sizeof err) == IR_BAD_ARGUMENT);

    // 9. Non-finite scalar emission rejected with IR_COMPUTATION_FAILED
    const Json nanRecipe{
        {"schemav", 1},
        {"recipe_id", "plugin-emit-nan"},
        {"steps", Json::array({
            {{"id", "cap"}, {"type", "capture"}, {"frames", 2}, {"frame_timeout_ms", 0}, {"output", "b0"}},
            {{"id", "nn"}, {"type", "analyze"}, {"method", "plugin:test.emit_nan"}, {"input", "b0"}}
        })}
    };
    const fs::path outNan = root.path() / "out_nan";
    CHECK(IR_RunRecipeJson(stGood.c_str(), nanRecipe.dump().c_str(), utf8(outNan).c_str(), nullptr, &rr, err, sizeof err) == IR_COMPUTATION_FAILED);
    CHECK(Json::parse(readText(outNan / "result.json")).at("run_status") == "ERROR");

    if (gFailures == 0)
        std::cout << "plugin_abi_test: ALL PASSED\n";
    return gFailures == 0 ? 0 : 1;
    } catch (const std::exception &e) {
        std::cerr << "UNHANDLED exception in plugin_abi_test: " << e.what() << '\n';
        return 1;
    }
}

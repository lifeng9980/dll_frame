#include "recipe_runtime_common.h"
#include "IR_analysis.h"
#include "IR_device.h"
#include "api_common.h"
#include "utf8_path.h"
#include "station/instruments/asio_link.h"
#include "station/instruments/device_lease.h"
#include "station/version.h"
#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <memory>
#include <optional>
#include <sstream>
#include <thread>

namespace ir::procedures::recipe {
using namespace ir::api;
namespace fs = std::filesystem;

namespace {

using ir::utf8::pathFromUtf8;

struct SavedBatchSnapshot {
    std::string inputSlot;
    std::string subdir;
    std::shared_ptr<const FrameBatch> batch;
};

uint64_t peakRecipeStorage(const RecipeConfig &recipe, IRGeometry geometry,
                           int32_t dataType, int64_t maxBatchBytes)
{
    struct BatchSlot {
        uint64_t bytes{};
        bool archived{};
    };

    uint64_t retained = 0;
    uint64_t peak = 0;
    std::map<std::string, BatchSlot> batchSlots;
    const auto recordCapture = [&](const CaptureStep &step) {
        auto &slot = batchSlots[step.outputSlot];
        const auto bytes = batchStorageBytes(geometry, step.frames, dataType, maxBatchBytes);
        if (!slot.archived && slot.bytes >= bytes)
            return;
        // The previous generation remains alive until the replacement is ready.
        retained = addBytes(retained, bytes);
        peak = std::max(peak, retained);
        if (!slot.archived)
            retained -= slot.bytes;
        slot = {bytes, false};
    };

    for (const auto &step : recipe.steps) {
        if (const auto *capture = std::get_if<CaptureStep>(&step)) {
            recordCapture(*capture);
        } else if (const auto *burst = std::get_if<RepeatBurstStep>(&step)) {
            // No saves are allowed inside a burst. Later iterations reuse the same capacity.
            for (const auto &inner : burst->steps)
                if (const auto *capture = std::get_if<CaptureStep>(&inner))
                    recordCapture(*capture);
        } else if (const auto *save = std::get_if<SaveRawStep>(&step)) {
            batchSlots.at(save->inputSlot).archived = true;
        }
    }

    const uint64_t pixelCount = static_cast<uint64_t>(pixels(geometry.height, geometry.width));
    // Estimate the final named slots separately from transient capture growth.
    // Runtime allocations check actual overlap with any maps already produced.
    uint64_t finalStorage = addBytes(retained, multiplyBytes(
        multiplyBytes(pixelCount, sizeof(double)), recipe.doubleMapSlotCount));
    finalStorage = addBytes(finalStorage, multiplyBytes(pixelCount, recipe.byteMaskSlotCount));
    finalStorage = addBytes(finalStorage, multiplyBytes(sizeof(IRGjbDriftContext), recipe.driftContextSlotCount));
    return std::max(peak, finalStorage);
}


void validatePhysicalMetricDomain(const AnalysisStep &step, IRGeometry geometry,
                                  int32_t dataType)
{
    const bool uses16BitPhysicalModel = step.method == "gb_evaluate" ||
        step.method == "gjb_evaluate" || step.method == "gjb_burst";
    const bool rawBitWidthUnsupported = geometry.valid_bits > 16 ||
        (dataType == IR_TYPE_U32 && geometry.valid_bits == 0);
    require(!rawBitWidthUnsupported || !uses16BitPhysicalModel, IR_UNSUPPORTED,
            "GB/GJB recipe metrics require a high-bit measurement model; valid_bits is not digital_full");
}

void validateInnerGeometry(const InnerStep &step, IRGeometry geom, int32_t dataType,
                           int64_t maxBatchElements)
{
    if (const auto *cap = std::get_if<CaptureStep>(&step)) {
        const auto elements = stackSize(pixels(geom.height, geom.width), cap->frames);
        require(elements <= maxBatchElements, IR_BAD_ARGUMENT,
                "Frame batch exceeds station.acquisition.max_batch_bytes");
    } else if (const auto *an = std::get_if<AnalysisStep>(&step)) {
        validatePhysicalMetricDomain(*an, geom, dataType);
        if (an->operations.checkGeometry)
            an->operations.checkGeometry(geom);
    }
}

std::string formatDoubleClassic(double val)
{
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(15) << val;
    return oss.str();
}

void writeCsvField(std::ostream &stream, std::string_view field)
{
    if (field.find_first_of(",\"\r\n") == std::string_view::npos) {
        stream << field;
        return;
    }
    stream << '"';
    for (char ch : field) {
        if (ch == '"') stream << '"';
        stream << ch;
    }
    stream << '"';
}

struct TopStepInfo {
    const StepRef *ref{nullptr};
    const char *typeName{""};
    int32_t initialStage{IR_RECIPE_STAGE_NONE};
};

TopStepInfo topStepInfo(const RecipeStep &step) noexcept
{
    return std::visit([](const auto &s) -> TopStepInfo {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::is_same_v<T, BlackbodyStep>) {
            return {&s.ref, "blackbody_stabilize", IR_RECIPE_STAGE_INSTRUMENT};
        } else if constexpr (std::is_same_v<T, PowerStep>) {
            const char *name = "power_read";
            if (s.operation == PowerStep::Operation::set) name = "power_set";
            else if (s.operation == PowerStep::Operation::output) name = "power_output";
            return {&s.ref, name, IR_RECIPE_STAGE_INSTRUMENT};
        } else if constexpr (std::is_same_v<T, PowerWaitStableStep>) {
            return {&s.ref, "power_wait_stable", IR_RECIPE_STAGE_INSTRUMENT};
        } else if constexpr (std::is_same_v<T, OvenStabilizeStep>) {
            return {&s.ref, "oven_stabilize", IR_RECIPE_STAGE_INSTRUMENT};
        } else if constexpr (std::is_same_v<T, OvenStandbyStep>) {
            return {&s.ref, "oven_standby", IR_RECIPE_STAGE_INSTRUMENT};
        } else if constexpr (std::is_same_v<T, DmmReadStep>) {
            return {&s.ref, "dmm_read", IR_RECIPE_STAGE_INSTRUMENT};
        } else if constexpr (std::is_same_v<T, DetectorTimingStep>) {
            return {&s.ref, "detector_timing", IR_RECIPE_STAGE_INSTRUMENT};
        } else if constexpr (std::is_same_v<T, DetectorGpolStep>) {
            return {&s.ref, "detector_gpol", IR_RECIPE_STAGE_INSTRUMENT};
        } else if constexpr (std::is_same_v<T, DetectorRegisterStep>) {
            return {&s.ref, "detector_register", IR_RECIPE_STAGE_INSTRUMENT};
        } else if constexpr (std::is_same_v<T, DetectorCurrentStep>) {
            return {&s.ref, "detector_current", IR_RECIPE_STAGE_INSTRUMENT};
        } else if constexpr (std::is_same_v<T, CoolerReadStep>) {
            return {&s.ref, "cooler_read", IR_RECIPE_STAGE_INSTRUMENT};
        } else if constexpr (std::is_same_v<T, FlushStep>) {
            return {&s.ref, "flush_frames", IR_RECIPE_STAGE_CAPTURE};
        } else if constexpr (std::is_same_v<T, CaptureStep>) {
            return {&s.ref, "capture", IR_RECIPE_STAGE_CAPTURE};
        } else if constexpr (std::is_same_v<T, AnalysisStep>) {
            return {&s.ref, "analyze", IR_RECIPE_STAGE_ANALYZE};
        } else if constexpr (std::is_same_v<T, SaveRawStep>) {
            return {&s.ref, "save_raw", IR_RECIPE_STAGE_ARCHIVE};
        } else if constexpr (std::is_same_v<T, RepeatBurstStep>) {
            return {&s.ref, "repeat_burst", IR_RECIPE_STAGE_CAPTURE};
        }
        return {};
    }, step);
}

struct RuntimeState {
    ir::acquisition::Capture &capture;
    const StationConfig &station;
    const RecipeConfig &recipe;
    const fs::path &destination;
    RecipeProgress &progress;
    IRFrameSourceInfo sourceInfo{};
    bool sourceOpened{false};
    bool sourceStarted{false};
    std::map<std::string, IRHandle> devices;
    std::optional<ir::instruments::DeviceLease> lease;
    std::vector<const PowerStep *> powerToSwitchOff;
    std::vector<std::string> ovensToStandby;
    ExecutionContext ctx;
    RecipeReadbacks readbacks;
    std::vector<SavedBatchSnapshot> savedSnapshots;
    uint64_t archivedOnlyBytes{0};
    std::vector<Json> burstRunsSummary;
    Json stepRecords = Json::array();
    bool destinationCreated{false};
    bool freshFramesRequired{false};

    uint64_t inflightBaseBytes() const
    {
        return addBytes(capture.bufferedBytes(), archivedOnlyBytes);
    }

    void requireInflightStorage(uint64_t extra = 0) const
    {
        const auto retained = addBytes(inflightBaseBytes(), ctx.retainedBytes());
        requireWithinMemoryLimit(addBytes(retained, extra), station.maxInflightBytes);
    }

    void createDestination()
    {
        if (destinationCreated)
            return;
        std::error_code error;
        const bool created = fs::create_directory(destination, error);
        if (!created || error) {
            throw Error(IR_IO_ERROR, "Cannot exclusively create the recipe output directory '" +
                        utf8::pathToUtf8(destination) + "'" +
                        (error ? ": " + utf8::systemErrorText(error) : ": already exists"));
        }
        destinationCreated = true;
    }

    void ensureCaptureStarted()
    {
        if (!sourceStarted) {
            capture.start();
            sourceStarted = true;
        }
    }

    void clearPendingFrames()
    {
        if (!freshFramesRequired || !capture.source || !capture.source->isLive())
            return;
        int32_t discarded = 0;
        capture.flush(0, 0, discarded);
        freshFramesRequired = false;
    }
};

void preflightRecipe(RuntimeState &rt)
{
    rt.progress.enter(IR_RECIPE_STAGE_PREPARE);
    rt.sourceInfo = rt.capture.open(rt.station.backend, rt.station.source.c_str(),
                                    rt.station.validBits, rt.station.queueCapacity,
                                    rt.station.maxInflightBytes);
    rt.ctx.geometry = rt.sourceInfo.geometry;
    rt.sourceOpened = true;
    rt.capture.checkStop();

    const uint64_t elementBytes = pixelElementBytes(rt.sourceInfo.data_type);
    require(elementBytes != 0, IR_UNSUPPORTED,
            "Recipe capture supports U16 or U32 pixel storage");
    const int64_t maxBatchElements = rt.station.maxBatchBytes / static_cast<int64_t>(elementBytes);
    for (const auto &step : rt.recipe.steps) {
        std::visit([&](const auto &s) {
            using T = std::decay_t<decltype(s)>;
            rt.progress.enter(IR_RECIPE_STAGE_PREPARE, &s.ref);
            if constexpr (std::is_same_v<T, CaptureStep>) {
                const auto elements = stackSize(
                    pixels(rt.ctx.geometry.height, rt.ctx.geometry.width), s.frames);
                require(elements <= maxBatchElements, IR_BAD_ARGUMENT,
                        "Frame batch exceeds station.acquisition.max_batch_bytes");
            } else if constexpr (std::is_same_v<T, AnalysisStep>) {
                validatePhysicalMetricDomain(s, rt.ctx.geometry, rt.sourceInfo.data_type);
                if (s.operations.checkGeometry)
                    s.operations.checkGeometry(rt.ctx.geometry);
            } else if constexpr (std::is_same_v<T, RepeatBurstStep>) {
                for (const auto &inner : s.steps) {
                    std::visit([&](const auto &is) {
                        rt.progress.enter(IR_RECIPE_STAGE_PREPARE, &is.ref);
                        validateInnerGeometry(inner, rt.ctx.geometry, rt.sourceInfo.data_type,
                                              maxBatchElements);
                    }, inner);
                }
            }
        }, step);
    }
    uint64_t requiredStorage = rt.capture.bufferedBytes();
    requiredStorage = addBytes(requiredStorage,
        peakRecipeStorage(rt.recipe, rt.ctx.geometry, rt.sourceInfo.data_type,
                          rt.station.maxBatchBytes));
    requireWithinMemoryLimit(requiredStorage, rt.station.maxInflightBytes);
    rt.capture.checkStop();
}

void openAndLeaseDevices(RuntimeState &rt)
{
    rt.progress.enter(IR_RECIPE_STAGE_RESERVE);
    std::vector<IRHandle> handles;
    handles.reserve(rt.recipe.deviceAliases.size());
    for (const auto &alias : rt.recipe.deviceAliases) {
        rt.capture.checkStop();
        const auto &cfg = rt.station.devices.at(alias);
        auto &handle = rt.devices[alias];
        char error[1024]{};
        const auto st = IR_OpenDevice(cfg.kind, cfg.connectionJson.c_str(), &handle, error, sizeof error);
        if (st != IR_OK)
            throw Error(st, "Cannot open device '" + alias + "': " + error);
        handles.push_back(handle);
    }
    rt.capture.checkStop();
    rt.lease.emplace(handles.data(), handles.size());
}

void executeCommonStep(RuntimeState &rt, const auto &s)
{
    using T = std::decay_t<decltype(s)>;
    if constexpr (std::is_same_v<T, BlackbodyStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_INSTRUMENT, &s.ref);
        rt.capture.checkStop();
        runControlBlackbody(rt.capture, rt.devices.at(s.device), s, rt.readbacks);
        rt.freshFramesRequired = true;
        rt.capture.checkStop();
    } else if constexpr (std::is_same_v<T, PowerStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_INSTRUMENT, &s.ref);
        rt.capture.checkStop();
        runControlPower(rt.devices.at(s.device), s, rt.readbacks, rt.powerToSwitchOff);
        if (s.operation != PowerStep::Operation::read)
            rt.freshFramesRequired = true;
        rt.capture.checkStop();
    } else if constexpr (std::is_same_v<T, PowerWaitStableStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_INSTRUMENT, &s.ref);
        rt.capture.checkStop();
        runControlPowerWaitStable(rt.capture, rt.devices.at(s.device), s, rt.readbacks);
        rt.freshFramesRequired = true;
        rt.capture.checkStop();
    } else if constexpr (std::is_same_v<T, OvenStabilizeStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_INSTRUMENT, &s.ref);
        rt.capture.checkStop();
        runControlOvenStabilize(rt.capture, rt.devices.at(s.device), s, rt.readbacks, rt.ovensToStandby);
        rt.freshFramesRequired = true;
        rt.capture.checkStop();
    } else if constexpr (std::is_same_v<T, OvenStandbyStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_INSTRUMENT, &s.ref);
        rt.capture.checkStop();
        runControlOvenStandby(rt.devices.at(s.device), s, rt.readbacks);
        rt.freshFramesRequired = true;
        rt.capture.checkStop();
    } else if constexpr (std::is_same_v<T, DmmReadStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_INSTRUMENT, &s.ref);
        rt.capture.checkStop();
        runControlDmmRead(rt.devices.at(s.device), s, rt.readbacks, rt.ctx);
        rt.capture.checkStop();
    } else if constexpr (std::is_same_v<T, DetectorTimingStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_INSTRUMENT, &s.ref);
        rt.capture.checkStop();
        runControlDetectorTiming(rt.devices.at(s.device), s, rt.readbacks);
        rt.freshFramesRequired = true;
        rt.capture.checkStop();
    } else if constexpr (std::is_same_v<T, DetectorGpolStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_INSTRUMENT, &s.ref);
        rt.capture.checkStop();
        runControlDetectorGpol(rt.devices.at(s.device), s, rt.readbacks);
        rt.freshFramesRequired = true;
        rt.capture.checkStop();
    } else if constexpr (std::is_same_v<T, DetectorRegisterStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_INSTRUMENT, &s.ref);
        rt.capture.checkStop();
        runControlDetectorRegister(rt.devices.at(s.device), s, rt.readbacks);
        rt.freshFramesRequired = true;
        rt.capture.checkStop();
    } else if constexpr (std::is_same_v<T, DetectorCurrentStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_INSTRUMENT, &s.ref);
        rt.capture.checkStop();
        runControlDetectorCurrent(rt.devices.at(s.device), s, rt.readbacks, rt.ctx);
        rt.capture.checkStop();
    } else if constexpr (std::is_same_v<T, CoolerReadStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_INSTRUMENT, &s.ref);
        rt.capture.checkStop();
        runControlCoolerRead(rt.devices.at(s.device), s, rt.readbacks, rt.ctx);
        rt.capture.checkStop();
    } else if constexpr (std::is_same_v<T, FlushStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_CAPTURE, &s.ref);
        rt.capture.checkStop();
        rt.ensureCaptureStarted();
        int32_t discarded = 0;
        rt.capture.flush(s.discardFrames, s.timeoutMs, discarded);
        rt.freshFramesRequired = false;
        rt.capture.checkStop();
    } else if constexpr (std::is_same_v<T, CaptureStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_CAPTURE, &s.ref);
        rt.capture.checkStop();
        const int64_t elements = stackSize(
            pixels(rt.ctx.geometry.height, rt.ctx.geometry.width), s.frames);
        const auto dataType = rt.sourceInfo.data_type;
        const auto frameCount = static_cast<std::size_t>(s.frames);
        const auto requiredBytes = batchStorageBytes(rt.ctx.geometry, s.frames, dataType,
                                                     rt.station.maxBatchBytes);
        const auto pixelBytes = requiredBytes - frameCount * sizeof(IRFrameStamp);
        auto slot = rt.ctx.batches.find(s.outputSlot);
        const bool hasBatch = slot != rt.ctx.batches.end();
        const bool archived = hasBatch && slot->second.use_count() > 1;
        if (hasBatch && !archived && slot->second->pixelCapacityBytes() >= pixelBytes &&
                slot->second->stamps.capacity() >= frameCount) {
            slot->second->resizePixels(dataType, static_cast<std::size_t>(elements));
            slot->second->stamps.resize(frameCount);
        } else {
            rt.requireInflightStorage(requiredBytes);
            auto next = std::make_shared<FrameBatch>();
            next->geometry = rt.ctx.geometry;
            next->resizePixels(dataType, static_cast<std::size_t>(elements));
            next->stamps.resize(frameCount);
            rt.requireInflightStorage(next->capacityBytes());
            const auto detachedBytes = archived ? slot->second->capacityBytes() : 0;
            slot = rt.ctx.batches.insert_or_assign(s.outputSlot, std::move(next)).first;
            rt.archivedOnlyBytes = addBytes(rt.archivedOnlyBytes, detachedBytes);
        }
        auto &batch = *slot->second;
        rt.ensureCaptureStarted();
        rt.clearPendingFrames();
        IRFrameBatchView readView{
            mutableFrameBatchArrayView(batch, s.frames),
            batch.geometry.valid_bits,
            batch.stamps.data(),
            s.frames
        };
        const auto keepCompleted = [&] {
            const int32_t completed = std::clamp(readView.pixels.frames, 0, s.frames);
            const auto pixelsPerFrame = static_cast<std::size_t>(elements / s.frames);
            batch.resizePixels(dataType,
                               pixelsPerFrame * static_cast<std::size_t>(completed));
            batch.stamps.resize(static_cast<std::size_t>(completed));
            return completed;
        };
        try {
            rt.capture.read(s.timeoutMs, readView);
        } catch (...) {
            rt.progress.result.completed_frames += keepCompleted();
            throw;
        }
        rt.progress.result.completed_frames += keepCompleted();
        rt.capture.checkStop();
        rt.requireInflightStorage();
    } else if constexpr (std::is_same_v<T, AnalysisStep>) {
        rt.progress.enter(IR_RECIPE_STAGE_ANALYZE, &s.ref);
        rt.capture.checkStop();
        AnalysisRunContext runCtx{
            rt.ctx,
            [&capture = rt.capture]() noexcept { return capture.isStopRequested(); },
            rt.inflightBaseBytes(),
            rt.station.maxInflightBytes
        };
        s.operations.execute(runCtx);
        rt.capture.checkStop();
        rt.requireInflightStorage();
    }
}

int32_t executeRepeatBurstStep(RuntimeState &rt, const RepeatBurstStep &rb)
{
    rt.progress.enter(IR_RECIPE_STAGE_CAPTURE, &rb.ref);
    const auto loopStart = std::chrono::steady_clock::now();
    std::ofstream csvStream;
    int32_t iterationsDone = 0;
    const auto recordCompletedBurst = [&] {
        if (iterationsDone == 0) {
            rt.burstRunsSummary.push_back({
                {"id", rb.ref.id},
                {"csv_file", rb.csvFile},
                {"iterations", 1}
            });
        } else {
            rt.burstRunsSummary.back()["iterations"] = iterationsDone + 1;
        }
    };
    for (;;) {
        rt.progress.enter(IR_RECIPE_STAGE_CAPTURE, &rb.ref);
        rt.capture.checkStop();
        if (rb.maxIterations > 0 && iterationsDone >= rb.maxIterations)
            break;
        const double elapsedBefore = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - loopStart).count();
        if (rb.durationSec > 0.0 && iterationsDone > 0 && elapsedBefore >= rb.durationSec)
            break;

        for (const auto &inner : rb.steps) {
            std::visit([&](const auto &s) { executeCommonStep(rt, s); }, inner);
        }

        rt.progress.enter(IR_RECIPE_STAGE_ARCHIVE, &rb.ref);
        if (!csvStream.is_open()) {
            rt.createDestination();
            const fs::path csvPath = rt.destination / pathFromUtf8(rb.csvFile);
            csvStream.open(csvPath, std::ios::binary | std::ios::out);
            require(csvStream.is_open(), IR_IO_ERROR,
                    "Cannot open burst summary CSV: " + rb.csvFile);
            csvStream << "iteration,timestamp_utc,elapsed_s";
            for (const auto &col : rb.recordMetrics) {
                const auto itUnit = rt.recipe.metricUnits.find(col);
                csvStream << ',';
                if (itUnit != rt.recipe.metricUnits.end() && !itUnit->second.empty())
                    writeCsvField(csvStream, col + " [" + itUnit->second + ']');
                else
                    writeCsvField(csvStream, col);
            }
            csvStream << '\n';
        }
        const double iterElapsed = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - loopStart).count();
        {
            std::ostringstream elapsedFmt;
            elapsedFmt.imbue(std::locale::classic());
            elapsedFmt << std::fixed << std::setprecision(3) << iterElapsed;
            csvStream << iterationsDone << ',' << utcTimestampNow() << ',' << elapsedFmt.str();
        }
        for (const auto &col : rb.recordMetrics) {
            const auto itVal = rt.ctx.scalarValues.find(col);
            require(itVal != rt.ctx.scalarValues.end(), IR_COMPUTATION_FAILED,
                    "repeat_burst record metric missing: " + col);
            csvStream << ',' << formatDoubleClassic(itVal->second);
        }
        csvStream << '\n';
        csvStream.flush();
        require(csvStream.good(), IR_IO_ERROR,
                "Failed flushing burst summary CSV: " + rb.csvFile);
        recordCompletedBurst();
        ++iterationsDone;
        if (rt.capture.source && rt.capture.source->isLive())
            rt.freshFramesRequired = true;

        const bool moreByCount = (rb.maxIterations == 0) || (iterationsDone < rb.maxIterations);
        const double elapsedAfter = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - loopStart).count();
        const bool moreByTime = (rb.durationSec <= 0.0) || (elapsedAfter < rb.durationSec);
        if (!moreByCount || !moreByTime)
            break;

        if (rb.intervalSec > 0.0) {
            rt.progress.enter(IR_RECIPE_STAGE_CAPTURE, &rb.ref);
            const auto waitStart = std::chrono::steady_clock::now();
            const double elapsedBeforeWait = std::chrono::duration<double>(
                waitStart - loopStart).count();
            const double waitSeconds = rb.durationSec > 0.0
                ? std::min(rb.intervalSec, std::max(0.0, rb.durationSec - elapsedBeforeWait))
                : rb.intervalSec;
            while (std::chrono::duration<double>(std::chrono::steady_clock::now() - waitStart).count() < waitSeconds) {
                rt.capture.checkStop();
                const double waited = std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - waitStart).count();
                const double remaining = waitSeconds - waited;
                if (remaining <= 0.0) break;
                std::this_thread::sleep_for(std::chrono::duration<double>(std::min(0.05, remaining)));
            }
        }
    }
    rt.progress.enter(IR_RECIPE_STAGE_CAPTURE, &rb.ref);
    return iterationsDone;
}

std::exception_ptr performSafetyCleanup(RuntimeState &rt, std::exception_ptr failure)
{
    RecipeCleanupFailure cleanup;
    if (rt.sourceOpened)
        cleanup.attempt(nullptr, [&] { rt.capture.close(); });
    for (auto it = rt.powerToSwitchOff.rbegin(); it != rt.powerToSwitchOff.rend(); ++it) {
        const auto &step = **it;
        const auto itDev = rt.devices.find(step.device);
        if (itDev == rt.devices.end() || !itDev->second)
            continue;
        cleanup.attempt(&step.ref, [&] {
            char error[1024]{};
            IRPowerReading reading{};
            checkStatus(IR_SetPowerOutput(itDev->second, step.channel, 0, &reading,
                                          error, sizeof error), error);
        });
    }
    if (rt.lease.has_value()) {
        for (const auto &sb : rt.recipe.standbyBlackbodies) {
            const auto itDev = rt.devices.find(sb.device);
            if (itDev == rt.devices.end() || !itDev->second)
                continue;
            cleanup.attempt(nullptr, [&] {
                char error[1024]{};
                double readback{};
                checkStatus(IR_SetBlackbody(itDev->second, sb.targetC, &readback,
                                            error, sizeof error), error);
            });
        }
        // Reverse of "ovens registered by an attempted step (registration order), then explicitly
        // configured ovens that were never reached (config order)". Iterating the existing
        // collections keeps the merged, de-duplicated order without building the temporary standby
        // list; the rest of the cleanup path is not claimed to be allocation-free (checkStatus and
        // the diagnostic text may still allocate). A step registers its oven before the set/wait
        // attempt, so a failed attempt is still covered; a configured-only oven is covered even
        // when its step was never reached; anything else is left alone.
        const auto stopStandbyOven = [&](const std::string &alias) {
            const auto itDev = rt.devices.find(alias);
            if (itDev == rt.devices.end() || !itDev->second)
                return;
            cleanup.attempt(nullptr, [&] {
                char error[1024]{};
                checkStatus(IR_StopOven(itDev->second, error, sizeof error), error);
            });
        };
        for (auto it = rt.recipe.standbyOvens.rbegin(); it != rt.recipe.standbyOvens.rend(); ++it) {
            if (std::find(rt.ovensToStandby.begin(), rt.ovensToStandby.end(), *it) !=
                rt.ovensToStandby.end())
                continue; // also registered at runtime; handled at its runtime position below
            stopStandbyOven(*it);
        }
        for (auto it = rt.ovensToStandby.rbegin(); it != rt.ovensToStandby.rend(); ++it)
            stopStandbyOven(*it);
    }
    rt.lease.reset();
    for (auto it = rt.devices.rbegin(); it != rt.devices.rend(); ++it) {
        if (!it->second) continue;
        cleanup.attempt(nullptr, [&] {
            char error[1024]{};
            checkStatus(IR_CloseDevice(it->second, error, sizeof error), error);
        });
    }
    rt.progress.result.cleanup_status = cleanup.status;
    if (!failure && cleanup.status != IR_OK) {
        rt.progress.enter(IR_RECIPE_STAGE_CLEANUP, cleanup.step);
        return std::make_exception_ptr(Error(cleanup.status, cleanup.detail));
    }
    return failure;
}

void writeDiagnosticFailureResult(RuntimeState &rt, const std::string &startedUtc,
                                  std::chrono::steady_clock::time_point runStartSteady,
                                  int32_t errCode, const char *errMsg) noexcept
{
    if (errCode == IR_BUSY)
        return;
    try {
        Json metricsJson = Json::object();
        for (const auto &[key, val] : rt.ctx.metrics)
            metricsJson[key] = val;

        const Json record{
            {"schemav", 1},
            {"recipe_id", rt.recipe.id},
            {"recipe", rt.recipe.definition},
            {"run_status", errCode == IR_CANCELLED ? "CANCELLED" : "ERROR"},
            {"error_code", errCode},
            {"error_status", statusName(errCode)},
            {"error_message", errMsg ? errMsg : ""},
            {"failed_stage", rt.progress.result.failed_stage},
            {"failed_stage_name", stageName(rt.progress.result.failed_stage)},
            {"failed_step_index", rt.progress.result.failed_step_index},
            {"backend", backendName(rt.station.backend)},
            {"source_name", rt.station.source},
            {"width", rt.ctx.geometry.width},
            {"height", rt.ctx.geometry.height},
            {"data_type", pixelDataTypeName(rt.sourceInfo.data_type)},
            {"valid_bits", rt.ctx.geometry.valid_bits},
            {"completed_frames", rt.progress.result.completed_frames},
            {"cleanup_status", rt.progress.result.cleanup_status},
            {"cleanup_status_name", statusName(rt.progress.result.cleanup_status)},
            {"raw_saved", false},
            {"saved_batches", Json::array()},
            {"burst_runs", rt.burstRunsSummary},
            {"step_records", rt.stepRecords},
            {"total_duration_ms", elapsedMsSince(runStartSteady)},
            {"station_version", IR_StationVersion()},
            {"analysis_version", IR_AnalysisVersion()},
            {"source_commit", ir::station::sourceCommit()},
            {"started_utc", startedUtc},
            {"finished_utc", utcTimestampNow()},
            {"conditions", rt.readbacks.conditions},
            {"instrument_readings", rt.readbacks.instruments},
            {"metrics", std::move(metricsJson)},
            {"limits", Json::array()}
        };
        rt.createDestination();
        writeTextFileAtomicOrDirect(rt.destination / "result.json",
                                    record.dump(2, ' ', false, Json::error_handler_t::replace) + '\n');
    } catch (...) {
    }
}

void archiveRecipeResult(RuntimeState &rt, const std::string &startedUtc,
                           std::chrono::steady_clock::time_point runStartSteady)
{
    rt.progress.enter(IR_RECIPE_STAGE_ARCHIVE);
    rt.capture.checkStop();

    bool limitsPass = true;
    int32_t passCount = 0;
    int32_t ngCount = 0;
    Json evaluatedLimits = Json::array();
    for (const auto &limit : rt.recipe.limits) {
        const auto itVal = rt.ctx.scalarValues.find(limit.metric);
        require(itVal != rt.ctx.scalarValues.end(), IR_COMPUTATION_FAILED,
                "Limit metric was not computed: " + limit.metric);
        const double actual = itVal->second;
        const bool pass = limit.isMaximum ? (actual <= limit.threshold) : (actual >= limit.threshold);
        const double margin = limit.isMaximum ? (limit.threshold - actual) : (actual - limit.threshold);
        limitsPass &= pass;
        if (pass) ++passCount;
        else ++ngCount;
        evaluatedLimits.push_back({
            {"metric", limit.metric},
            {"operator", limit.isMaximum ? "max" : "min"},
            {"value", limit.threshold},
            {"unit", limit.unit},
            {"actual", actual},
            {"margin", margin},
            {"result", pass ? "PASS" : "NG"}
        });
    }
    const char *runStatus = rt.recipe.limits.empty() ? "COMPLETED" : (limitsPass ? "PASS" : "NG");

    Json metricsJson = Json::object();
    for (const auto &[key, val] : rt.ctx.metrics)
        metricsJson[key] = val;

    Json savedBatchesMeta = Json::array();
    std::vector<SavedBatchRef> batchRefs;
    batchRefs.reserve(rt.savedSnapshots.size());
    for (const auto &snap : rt.savedSnapshots) {
        const auto &batch = *snap.batch;
        batchRefs.push_back({snap.subdir, &batch});
        savedBatchesMeta.push_back({
            {"input", snap.inputSlot},
            {"subdir", snap.subdir},
            {"frames", batch.stamps.size()},
            {"width", batch.geometry.width},
            {"height", batch.geometry.height},
            {"data_type", pixelDataTypeName(batch.dataType())},
            {"valid_bits", batch.geometry.valid_bits}
        });
    }

    const Json record{
        {"schemav", 1},
        {"recipe_id", rt.recipe.id},
        {"recipe", rt.recipe.definition},
        {"run_status", runStatus},
        {"backend", backendName(rt.station.backend)},
        {"source_name", rt.station.source},
        {"width", rt.ctx.geometry.width},
        {"height", rt.ctx.geometry.height},
        {"data_type", pixelDataTypeName(rt.sourceInfo.data_type)},
        {"valid_bits", rt.ctx.geometry.valid_bits},
        {"completed_frames", rt.progress.result.completed_frames},
        {"cleanup_status", rt.progress.result.cleanup_status},
        {"cleanup_status_name", statusName(rt.progress.result.cleanup_status)},
        {"raw_saved", !rt.savedSnapshots.empty()},
        {"saved_batches", std::move(savedBatchesMeta)},
        {"burst_runs", rt.burstRunsSummary},
        {"step_records", rt.stepRecords},
        {"total_duration_ms", elapsedMsSince(runStartSteady)},
        {"station_version", IR_StationVersion()},
        {"analysis_version", IR_AnalysisVersion()},
        {"source_commit", ir::station::sourceCommit()},
        {"started_utc", startedUtc},
        {"finished_utc", utcTimestampNow()},
        {"conditions", rt.readbacks.conditions},
        {"instrument_readings", rt.readbacks.instruments},
        {"metrics", std::move(metricsJson)},
        {"limits", std::move(evaluatedLimits)},
        {"limits_summary", {
            {"total", passCount + ngCount},
            {"pass", passCount},
            {"ng", ngCount}
        }}
    };
    const auto text = record.dump(2) + '\n';

    if (!rt.destinationCreated) {
        saveRecipeArtifacts(rt.destination, batchRefs, text);
    } else {
        for (const auto &ref : batchRefs) {
            const auto targetDir = ref.subdir.empty()
                ? rt.destination
                : (rt.destination / pathFromUtf8(ref.subdir));
            writeFrameBatchFiles(targetDir, *ref.batch);
        }
        writeTextFileAtomicOrDirect(rt.destination / "result.json", text);
    }
    rt.progress.enter(IR_RECIPE_STAGE_NONE);
}

} // namespace

void runRecipe(const char *stationJson,
               const std::function<RecipeConfig(const StationConfig &)> &prepareRecipe,
               const char *directory, IRRecipeResult &result, const IRRecipeRunOptions *options)
{
    if (options != nullptr) {
        require(options->struct_size == sizeof(IRRecipeRunOptions), IR_BAD_ARGUMENT,
                "Invalid IRRecipeRunOptions struct_size");
        require(options->flags == 0, IR_BAD_ARGUMENT, "IRRecipeRunOptions.flags must be 0");
    }
    RecipeProgress progress{result};
    progress.enter(IR_RECIPE_STAGE_RESERVE);
    Measurement measurement;
    progress.enter(IR_RECIPE_STAGE_VALIDATE);
    require(directory && *directory, IR_BAD_ARGUMENT, "Specify a new output directory");
    const auto destination = fs::absolute(pathFromUtf8(directory));
    checkDestination(destination);
    const auto startedUtc = utcTimestampNow();
    const auto runStartSteady = std::chrono::steady_clock::now();

    StationConfig station;
    RecipeConfig recipe;
    RuntimeState rt{measurement.frames(), station, recipe, destination, progress};

    try {
        station = parseStation(stationJson);
        rt.capture.checkStop();
        recipe = prepareRecipe(station);
        rt.capture.checkStop();

        std::exception_ptr failure;
        try {
            // End the instrument cancellation scope before running safety cleanup.
            const transport::CancellationScope instrumentCancellation(&rt.capture, [](const void *context) noexcept {
                return static_cast<const acquisition::Capture *>(context)->isStopRequested();
            });
            preflightRecipe(rt);
            openAndLeaseDevices(rt);

            for (const auto &step : recipe.steps) {
                const TopStepInfo sInfo = topStepInfo(step);
                const std::string stepStartUtc = utcTimestampNow();
                const auto stepStartSteady = std::chrono::steady_clock::now();
                emitRecipeStepEvent(options, IR_STEP_EVENT_STARTED, *sInfo.ref,
                                    sInfo.initialStage, IR_OK, 0.0, sInfo.typeName);
                int32_t burstIterationsForRecord = -1;
                try {
                    if (const auto *sr = std::get_if<SaveRawStep>(&step)) {
                        rt.progress.enter(IR_RECIPE_STAGE_ARCHIVE, &sr->ref);
                        rt.capture.checkStop();
                        rt.savedSnapshots.push_back({sr->inputSlot, sr->subdir,
                                                     rt.ctx.batches.at(sr->inputSlot)});
                    } else if (const auto *rb = std::get_if<RepeatBurstStep>(&step)) {
                        burstIterationsForRecord = executeRepeatBurstStep(rt, *rb);
                    } else {
                        std::visit([&](const auto &s) { executeCommonStep(rt, s); }, step);
                    }
                } catch (const Error &e) {
                    emitRecipeStepEvent(options, IR_STEP_EVENT_FAILED, *sInfo.ref,
                                        result.failed_stage, e.code, elapsedMsSince(stepStartSteady),
                                        sInfo.typeName, e.what());
                    throw;
                } catch (const std::exception &e) {
                    emitRecipeStepEvent(options, IR_STEP_EVENT_FAILED, *sInfo.ref,
                                        result.failed_stage, exceptionToStatus(e),
                                        elapsedMsSince(stepStartSteady), sInfo.typeName, e.what());
                    throw;
                } catch (...) {
                    emitRecipeStepEvent(options, IR_STEP_EVENT_FAILED, *sInfo.ref,
                                        result.failed_stage, IR_COMPUTATION_FAILED,
                                        elapsedMsSince(stepStartSteady), sInfo.typeName, "Unknown error");
                    throw;
                }
                const double durationMs = elapsedMsSince(stepStartSteady);
                const int32_t finalStage = sInfo.initialStage;
                Json rec{
                    {"index", sInfo.ref->index},
                    {"id", sInfo.ref->id},
                    {"type", sInfo.typeName},
                    {"stage", finalStage},
                    {"stage_name", stageName(finalStage)},
                    {"started_utc", stepStartUtc},
                    {"finished_utc", utcTimestampNow()},
                    {"duration_ms", durationMs},
                    {"status", "OK"}
                };
                if (burstIterationsForRecord >= 0)
                    rec["iterations"] = burstIterationsForRecord;
                rt.stepRecords.push_back(std::move(rec));
                emitRecipeStepEvent(options, IR_STEP_EVENT_COMPLETED, *sInfo.ref,
                                    finalStage, IR_OK, durationMs, sInfo.typeName);
            }
            rt.progress.enter(IR_RECIPE_STAGE_ARCHIVE);
            rt.capture.checkStop();
        } catch (...) {
            failure = std::current_exception();
        }

        failure = performSafetyCleanup(rt, failure);
        if (failure)
            std::rethrow_exception(failure);
        archiveRecipeResult(rt, startedUtc, runStartSteady);
    } catch (const Error &error) {
        writeDiagnosticFailureResult(rt, startedUtc, runStartSteady, error.code, error.what());
        if (progress.step)
            throw Error(error.code, "Step '" + progress.step->id + "' failed: " + error.what());
        throw;
    } catch (const std::exception &error) {
        writeDiagnosticFailureResult(rt, startedUtc, runStartSteady,
                                     exceptionToStatus(error), error.what());
        throw;
    } catch (...) {
        writeDiagnosticFailureResult(rt, startedUtc, runStartSteady, IR_COMPUTATION_FAILED, "Unknown error");
        throw;
    }
}

} // namespace ir::procedures::recipe

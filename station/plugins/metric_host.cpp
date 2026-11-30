#include "IR_metric_host.h"

#include "api_common.h"
#include "IR_analysis.h"
#include "plugin_loader.h"
#include "utf8_path.h"

#include <algorithm>
#include <cstddef>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace {

using ir::utf8::pathFromUtf8;

constexpr uint64_t kDefaultMaxBytes = 256ull * 1024ull * 1024ull;

bool checkedMul(uint64_t a, uint64_t b, uint64_t &out) noexcept
{
    if (a != 0 && b > std::numeric_limits<uint64_t>::max() / a)
        return false;
    out = a * b;
    return true;
}

bool isFinite(double v) noexcept
{
    return std::isfinite(v);
}

} // namespace

/* The opaque C handle. Holds only the private loader registry plus a per-handle run lock; no
 * Recipe/station types and no second library cache (the loader owns the process-wide cache). */
struct IRMetricHost {
    ir::plugins::PluginLibrary library;
    std::mutex runMutex;
};

namespace {

using ir::plugins::LoadedMetricPlugin;

extern "C" {
int32_t cbRequireInputSlot(void *, const char *, int32_t, int32_t, int32_t *) noexcept;
int32_t cbBindOutputSlot(void *, const char *, int32_t, int32_t, int32_t *) noexcept;
int32_t cbDeclareScalarOutput(void *, const char *, const char *) noexcept;
int32_t cbHasSlot(void *, const char *) noexcept;
int32_t cbGetSlot(void *, const char *, IRSlotView *) noexcept;
int32_t cbAllocDoubleMap(void *, const char *, int32_t, int32_t, double **) noexcept;
int32_t cbAllocByteMask(void *, const char *, int32_t, int32_t, uint8_t **) noexcept;
int32_t cbEmitScalar(void *, const char *, double) noexcept;
int32_t cbIsCancelled(void *) noexcept;
void cbLogMessage(void *, int32_t, const char *) noexcept;
}

struct CallInput {
    const IRMetricHostInput *input{nullptr};
    IRSlotView view{};
};

struct CallMap {
    IRMetricHostMap *map{nullptr};
};

struct CallMask {
    IRMetricHostMask *mask{nullptr};
};

struct CallScalar {
    IRMetricHostScalar *scalar{nullptr};
    std::string unit;
};

/* Prepare phase: maps caller-provided inputs/outputs onto the plugin's declared keys. The host
 * itself does not interpret station/Recipe JSON; only the plugin's own params are forwarded. */
class PrepareBridge {
public:
    PrepareBridge(std::map<std::string, CallInput, std::less<>> &inputs,
                  std::map<std::string, CallMap, std::less<>> &maps,
                  std::map<std::string, CallMask, std::less<>> &masks,
                  std::map<std::string, CallScalar, std::less<>> &scalars,
                  const std::string &method)
        : inputs_(inputs), maps_(maps), masks_(masks), scalars_(scalars), method_(method)
    {
        vtable_.prepare_ctx = this;
        vtable_.require_input_slot = &cbRequireInputSlot;
        vtable_.bind_output_slot = &cbBindOutputSlot;
        vtable_.declare_scalar_output = &cbDeclareScalarOutput;
    }

    const IRPrepareCallbacks *vtable() const noexcept { return &vtable_; }
    int32_t firstError() const noexcept { return firstError_; }
    const std::string &lastError() const noexcept { return lastError_; }
    const std::map<std::string, bool> &declaredScalars() const noexcept { return declaredScalars_; }

    int32_t requireInput(const char *key, int32_t expectedKind, int32_t required, int32_t *bound)
    {
        if (!key || !*key || bound == nullptr)
            return record(IR_NULL_POINTER, "require_input_slot: key/bound must not be null");
        if (expectedKind != IR_PLUGIN_SLOT_BATCH &&
            expectedKind != IR_PLUGIN_SLOT_DOUBLE_MAP &&
            expectedKind != IR_PLUGIN_SLOT_BYTE_MASK &&
            expectedKind != IR_PLUGIN_SLOT_DRIFT_CONTEXT)
            return record(IR_UNSUPPORTED,
                          std::string("require_input_slot: input slot kind ") +
                              std::to_string(expectedKind) +
                              " is not supported by the standalone host");
        auto it = inputs_.find(key);
        if (it == inputs_.end()) {
            *bound = 0;
            if (required != 0)
                return record(IR_BAD_ARGUMENT,
                              std::string("require_input_slot: required input '") + key +
                                  "' was not provided");
            return IR_OK;
        }
        if (it->second.view.slot_kind != expectedKind)
            return record(IR_BAD_ARGUMENT,
                          std::string("require_input_slot: input '") + key +
                              "' was provided with a different slot kind");
        if (it->second.input == nullptr)
            return record(IR_BAD_ARGUMENT, "require_input_slot: duplicate input key");
        if (!declaredInputs_.emplace(key, true).second)
            return record(IR_BAD_ARGUMENT, std::string("require_input_slot: duplicate key '") + key + "'");
        *bound = 1;
        return IR_OK;
    }

    int32_t bindOutput(const char *key, int32_t slotKind, int32_t required, int32_t *bound)
    {
        if (!key || !*key || bound == nullptr)
            return record(IR_NULL_POINTER, "bind_output_slot: key/bound must not be null");
        if (slotKind != IR_PLUGIN_SLOT_DOUBLE_MAP && slotKind != IR_PLUGIN_SLOT_BYTE_MASK)
            return record(IR_BAD_ARGUMENT,
                          std::string("bind_output_slot: slot kind ") + std::to_string(slotKind) +
                              " is not a supported output (double_map / byte_mask)");
        const bool isMask = slotKind == IR_PLUGIN_SLOT_BYTE_MASK;
        const bool present = isMask ? masks_.find(key) != masks_.end()
                                    : maps_.find(key) != maps_.end();
        if (!present) {
            *bound = 0;
            if (required != 0)
                return record(IR_BAD_ARGUMENT,
                              std::string("bind_output_slot: required ") +
                                  (isMask ? "byte_mask" : "double_map") + " output '" + key +
                                  "' has no caller buffer");
            return IR_OK;
        }
        if (!boundOutputs_.emplace(key, true).second)
            return record(IR_BAD_ARGUMENT, std::string("bind_output_slot: duplicate output '") + key + "'");
        *bound = 1;
        return IR_OK;
    }

    int32_t declareScalar(const char *suffix, const char *unitUtf8)
    {
        if (!suffix || !*suffix)
            return record(IR_NULL_POINTER, "declare_scalar_output: suffix must not be empty");
        auto it = scalars_.find(suffix);
        if (it == scalars_.end())
            return record(IR_BAD_ARGUMENT,
                          std::string("declare_scalar_output: caller did not provide scalar '") +
                              suffix + "'");
        if (!declaredScalars_.emplace(suffix, true).second)
            return record(IR_BAD_ARGUMENT,
                          std::string("declare_scalar_output: duplicate suffix '") + suffix + "'");
        if (unitUtf8)
            it->second.unit = unitUtf8;
        return IR_OK;
    }

    /* After prepare: every caller entry must have been consumed by the plugin; every required
     * declaration must be present; nothing else is silently ignored. */
    int32_t validateCoverage()
    {
        for (const auto &[key, _] : inputs_) {
            if (declaredInputs_.find(key) == declaredInputs_.end())
                return record(IR_BAD_ARGUMENT, "input '" + key + "' was not declared by " + method_);
        }
        for (const auto &[key, _] : maps_) {
            if (boundOutputs_.find(key) == boundOutputs_.end())
                return record(IR_BAD_ARGUMENT, "output buffer '" + key + "' was not bound by " + method_);
            if (maps_.at(key).map == nullptr || maps_.at(key).map->data == nullptr ||
                maps_.at(key).map->width <= 0 || maps_.at(key).map->height <= 0)
                return record(IR_BAD_ARGUMENT, "output buffer '" + key + "' is invalid");
        }
        for (const auto &[key, entry] : scalars_) {
            if (declaredScalars_.find(key) == declaredScalars_.end())
                return record(IR_BAD_ARGUMENT, "scalar '" + key + "' was not declared by " + method_);
            // ``unit`` is an optional caller expectation: when set it must match the plugin's
            // declared unit exactly (a plugin that declares no unit cannot satisfy an expectation).
            if (entry.scalar != nullptr && entry.scalar->unit != nullptr &&
                entry.unit != entry.scalar->unit) {
                return record(IR_BAD_ARGUMENT,
                              "scalar '" + key + "' unit mismatch: caller expects '" +
                                  entry.scalar->unit + "', plugin declares '" + entry.unit + "'");
            }
        }
        return firstError_;
    }

private:
    int32_t record(int32_t code, const std::string &text)
    {
        if (firstError_ == IR_OK) {
            firstError_ = code;
            try {
                lastError_ = text;
            } catch (...) {
                // Keep the status even if the diagnostic allocation fails.
            }
        }
        return code;
    }

    /* Allocation-free fallback used by the extern "C" trampolines when a callback body throws
     * (e.g. bad_alloc while formatting a diagnostic). */
    void recordCode(int32_t code) noexcept
    {
        if (firstError_ == IR_OK)
            firstError_ = code;
    }

    friend int32_t cbRequireInputSlot(void *, const char *, int32_t, int32_t, int32_t *) noexcept;
    friend int32_t cbBindOutputSlot(void *, const char *, int32_t, int32_t, int32_t *) noexcept;
    friend int32_t cbDeclareScalarOutput(void *, const char *, const char *) noexcept;

    std::map<std::string, CallInput, std::less<>> &inputs_;
    std::map<std::string, CallMap, std::less<>> &maps_;
    std::map<std::string, CallMask, std::less<>> &masks_;
    std::map<std::string, CallScalar, std::less<>> &scalars_;
    const std::string &method_;
    std::map<std::string, bool> declaredInputs_;
    std::map<std::string, bool> boundOutputs_;
    std::map<std::string, bool> declaredScalars_;
    int32_t firstError_{IR_OK};
    std::string lastError_;
    IRPrepareCallbacks vtable_{};
};

int32_t cbRequireInputSlot(void *ctx, const char *key, int32_t kind, int32_t required,
                           int32_t *bound) noexcept
{
    if (!ctx)
        return IR_NULL_POINTER;
    auto *bridge = static_cast<PrepareBridge *>(ctx);
    try {
        return bridge->requireInput(key, kind, required, bound);
    } catch (...) {
        bridge->recordCode(IR_COMPUTATION_FAILED);
        return IR_COMPUTATION_FAILED;
    }
}

int32_t cbBindOutputSlot(void *ctx, const char *key, int32_t kind, int32_t required,
                         int32_t *bound) noexcept
{
    if (!ctx)
        return IR_NULL_POINTER;
    auto *bridge = static_cast<PrepareBridge *>(ctx);
    try {
        return bridge->bindOutput(key, kind, required, bound);
    } catch (...) {
        bridge->recordCode(IR_COMPUTATION_FAILED);
        return IR_COMPUTATION_FAILED;
    }
}

int32_t cbDeclareScalarOutput(void *ctx, const char *suffix, const char *unit) noexcept
{
    if (!ctx)
        return IR_NULL_POINTER;
    auto *bridge = static_cast<PrepareBridge *>(ctx);
    try {
        return bridge->declareScalar(suffix, unit);
    } catch (...) {
        bridge->recordCode(IR_COMPUTATION_FAILED);
        return IR_COMPUTATION_FAILED;
    }
}

/* Execute phase: hands the plugin only the typed data it declared, into host-owned scratch, and
 * publishes to caller buffers only after everything succeeded. */
class ExecuteBridge {
public:
    ExecuteBridge(std::map<std::string, CallInput, std::less<>> &inputs,
                  std::map<std::string, CallMap, std::less<>> &maps,
                  std::map<std::string, CallMask, std::less<>> &masks,
                  std::map<std::string, CallScalar, std::less<>> &scalars,
                  const IRMetricHostRunOptions &options, uint64_t budget)
        : inputs_(inputs), maps_(maps), masks_(masks), scalars_(scalars), options_(options),
          budget_(budget)
    {
        vtable_.host_ctx = this;
        vtable_.has_slot = &cbHasSlot;
        vtable_.get_slot = &cbGetSlot;
        vtable_.alloc_double_map = &cbAllocDoubleMap;
        vtable_.alloc_byte_mask = &cbAllocByteMask;
        vtable_.emit_scalar = &cbEmitScalar;
        vtable_.is_cancelled = &cbIsCancelled;
        vtable_.log_message = &cbLogMessage;
    }

    const IRHostCallbacks *vtable() const noexcept { return &vtable_; }
    int32_t firstError() const noexcept { return firstError_; }
    const std::string &lastError() const noexcept { return lastError_; }
    uint64_t bytesUsed() const noexcept { return bytesUsed_; }
    bool hasAllocated(const std::string &key) const noexcept
    {
        return scratch_.find(key) != scratch_.end();
    }
    bool wasEmitted(const std::string &suffix) const noexcept
    {
        return emitted_.find(suffix) != emitted_.end();
    }
    bool hasAllocatedMask(const std::string &key) const noexcept
    {
        return scratchMasks_.find(key) != scratchMasks_.end();
    }

    /* Copies scratch into the caller buffers; called only after a fully successful execute. */
    void publish(IRMetricHostRunResult &result) noexcept
    {
        for (auto &[key, buffer] : scratch_) {
            auto it = maps_.find(key);
            if (it == maps_.end() || it->second.map == nullptr || it->second.map->data == nullptr)
                continue;
            const auto pixels = static_cast<size_t>(it->second.map->width) *
                                static_cast<size_t>(it->second.map->height);
            std::memcpy(it->second.map->data, buffer.data(), pixels * sizeof(double));
        }
        for (auto &[key, buffer] : scratchMasks_) {
            auto it = masks_.find(key);
            if (it == masks_.end() || it->second.mask == nullptr || it->second.mask->data == nullptr)
                continue;
            const auto pixels = static_cast<size_t>(it->second.mask->width) *
                                static_cast<size_t>(it->second.mask->height);
            std::memcpy(it->second.mask->data, buffer.data(), pixels);
        }
        for (const auto &[suffix, value] : emitted_) {
            auto it = scalars_.find(suffix);
            if (it != scalars_.end() && it->second.scalar != nullptr)
                it->second.scalar->value = value;
        }
        result.maps_written = static_cast<uint32_t>(scratch_.size());
        result.masks_written = static_cast<uint32_t>(scratchMasks_.size());
        result.scalars_written = static_cast<uint32_t>(emitted_.size());
        result.bytes_used = bytesUsed_;
    }

private:
    int32_t record(int32_t code, const std::string &text)
    {
        if (firstError_ == IR_OK) {
            firstError_ = code;
            lastError_ = text;
        }
        return code;
    }

    void recordCode(int32_t code) noexcept
    {
        if (firstError_ == IR_OK)
            firstError_ = code;
    }

    bool cancelled() const
    {
        return options_.is_cancelled != nullptr && options_.is_cancelled(options_.cancel_ctx) != 0;
    }

    int32_t hasSlot(const char *key) noexcept
    {
        if (!key || !*key)
            return 0;
        return (inputs_.find(key) != inputs_.end() || maps_.find(key) != maps_.end()) ? 1 : 0;
    }

    int32_t getSlot(const char *key, IRSlotView *out)
    {
        if (!key || !out)
            return record(IR_NULL_POINTER, "get_slot: key/view must not be null");
        *out = IRSlotView{};
        auto it = inputs_.find(key);
        if (it == inputs_.end())
            return record(IR_BAD_ARGUMENT, std::string("get_slot: undeclared input '") + key + "'");
        *out = it->second.view;
        return IR_OK;
    }

    int32_t allocDoubleMap(const char *key, int32_t width, int32_t height, double **out)
    {
        if (cancelled())
            return record(IR_CANCELLED, "cancelled");
        if (!key || !out)
            return record(IR_NULL_POINTER, "alloc_double_map: key/out must not be null");
        *out = nullptr;
        auto it = maps_.find(key);
        if (it == maps_.end() || !it->second.map)
            return record(IR_BAD_ARGUMENT, std::string("alloc_double_map: unbound output '") + key + "'");
        if (width <= 0 || height <= 0)
            return record(IR_BAD_ARGUMENT, "alloc_double_map: width/height must be positive");
        if (width != it->second.map->width || height != it->second.map->height)
            return record(IR_BAD_ARGUMENT,
                          std::string("alloc_double_map: '") + key +
                              "' geometry does not match the caller buffer");
        if (scratch_.find(key) != scratch_.end())
            return record(IR_BAD_ARGUMENT, std::string("alloc_double_map: '") + key +
                                               "' was already allocated in this call");
        uint64_t bytes = 0;
        if (!checkedMul(static_cast<uint64_t>(width), static_cast<uint64_t>(height), bytes) ||
            !checkedMul(bytes, sizeof(double), bytes))
            return record(IR_BAD_ARGUMENT, "alloc_double_map: size overflow");
        if (bytes > budget_ || bytesUsed_ > budget_ - bytes)
            return record(IR_BAD_ARGUMENT, "alloc_double_map: output budget exceeded");
        scratch_.emplace(key, std::vector<double>(static_cast<size_t>(bytes / sizeof(double)), 0.0));
        bytesUsed_ += bytes;
        *out = scratch_[key].data();
        return IR_OK;
    }

    int32_t allocByteMask(const char *key, int32_t width, int32_t height, uint8_t **out)
    {
        if (cancelled())
            return record(IR_CANCELLED, "cancelled");
        if (!key || !out)
            return record(IR_NULL_POINTER, "alloc_byte_mask: key/out must not be null");
        *out = nullptr;
        auto it = masks_.find(key);
        if (it == masks_.end() || !it->second.mask)
            return record(IR_BAD_ARGUMENT, std::string("alloc_byte_mask: unbound output '") + key + "'");
        if (width <= 0 || height <= 0)
            return record(IR_BAD_ARGUMENT, "alloc_byte_mask: width/height must be positive");
        if (width != it->second.mask->width || height != it->second.mask->height)
            return record(IR_BAD_ARGUMENT,
                          std::string("alloc_byte_mask: '") + key +
                              "' geometry does not match the caller buffer");
        if (scratchMasks_.find(key) != scratchMasks_.end())
            return record(IR_BAD_ARGUMENT, std::string("alloc_byte_mask: '") + key +
                                               "' was already allocated in this call");
        uint64_t bytes = 0;
        if (!checkedMul(static_cast<uint64_t>(width), static_cast<uint64_t>(height), bytes))
            return record(IR_BAD_ARGUMENT, "alloc_byte_mask: size overflow");
        if (bytes > budget_ || bytesUsed_ > budget_ - bytes)
            return record(IR_BAD_ARGUMENT, "alloc_byte_mask: output budget exceeded");
        scratchMasks_.emplace(key, std::vector<uint8_t>(static_cast<size_t>(bytes), 0));
        bytesUsed_ += bytes;
        *out = scratchMasks_[key].data();
        return IR_OK;
    }

    int32_t emitScalar(const char *suffix, double value)
    {
        if (cancelled())
            return record(IR_CANCELLED, "cancelled");
        if (!suffix)
            return record(IR_NULL_POINTER, "emit_scalar: suffix must not be null");
        if (!isFinite(value))
            return record(IR_COMPUTATION_FAILED, "emit_scalar: value must be finite");
        if (scalars_.find(suffix) == scalars_.end())
            return record(IR_BAD_ARGUMENT, std::string("emit_scalar: undeclared suffix '") + suffix + "'");
        if (!emitted_.emplace(suffix, value).second)
            return record(IR_BAD_ARGUMENT, std::string("emit_scalar: duplicate suffix '") + suffix + "'");
        return IR_OK;
    }

    friend int32_t cbHasSlot(void *, const char *) noexcept;
    friend int32_t cbGetSlot(void *, const char *, IRSlotView *) noexcept;
    friend int32_t cbAllocDoubleMap(void *, const char *, int32_t, int32_t, double **) noexcept;
    friend int32_t cbAllocByteMask(void *, const char *, int32_t, int32_t, uint8_t **) noexcept;
    friend int32_t cbEmitScalar(void *, const char *, double) noexcept;
    friend int32_t cbIsCancelled(void *) noexcept;

    std::map<std::string, CallInput, std::less<>> &inputs_;
    std::map<std::string, CallMap, std::less<>> &maps_;
    std::map<std::string, CallMask, std::less<>> &masks_;
    std::map<std::string, CallScalar, std::less<>> &scalars_;
    const IRMetricHostRunOptions &options_;
    uint64_t budget_{0};
    std::map<std::string, std::vector<double>, std::less<>> scratch_;
    std::map<std::string, std::vector<uint8_t>, std::less<>> scratchMasks_;
    std::map<std::string, double, std::less<>> emitted_;
    uint64_t bytesUsed_{0};
    int32_t firstError_{IR_OK};
    std::string lastError_;
    IRHostCallbacks vtable_{};
};

int32_t cbHasSlot(void *ctx, const char *key) noexcept
{
    if (!ctx)
        return 0;
    auto *bridge = static_cast<ExecuteBridge *>(ctx);
    try {
        return bridge->hasSlot(key);
    } catch (...) {
        bridge->recordCode(IR_COMPUTATION_FAILED);
        return 0;
    }
}

int32_t cbGetSlot(void *ctx, const char *key, IRSlotView *out) noexcept
{
    if (!ctx)
        return IR_NULL_POINTER;
    auto *bridge = static_cast<ExecuteBridge *>(ctx);
    try {
        return bridge->getSlot(key, out);
    } catch (...) {
        bridge->recordCode(IR_COMPUTATION_FAILED);
        return IR_COMPUTATION_FAILED;
    }
}

int32_t cbAllocDoubleMap(void *ctx, const char *key, int32_t w, int32_t h,
                              double **out) noexcept
{
    if (!ctx)
        return IR_NULL_POINTER;
    auto *bridge = static_cast<ExecuteBridge *>(ctx);
    try {
        return bridge->allocDoubleMap(key, w, h, out);
    } catch (...) {
        bridge->recordCode(IR_COMPUTATION_FAILED);
        return IR_COMPUTATION_FAILED;
    }
}

int32_t cbAllocByteMask(void *ctx, const char *key, int32_t w, int32_t h,
                        uint8_t **out) noexcept
{
    if (!ctx)
        return IR_NULL_POINTER;
    auto *bridge = static_cast<ExecuteBridge *>(ctx);
    try {
        return bridge->allocByteMask(key, w, h, out);
    } catch (...) {
        bridge->recordCode(IR_COMPUTATION_FAILED);
        return IR_COMPUTATION_FAILED;
    }
}

int32_t cbEmitScalar(void *ctx, const char *suffix, double value) noexcept
{
    if (!ctx)
        return IR_NULL_POINTER;
    auto *bridge = static_cast<ExecuteBridge *>(ctx);
    try {
        return bridge->emitScalar(suffix, value);
    } catch (...) {
        bridge->recordCode(IR_COMPUTATION_FAILED);
        return IR_COMPUTATION_FAILED;
    }
}

int32_t cbIsCancelled(void *ctx) noexcept
{
    if (!ctx)
        return 0;
    auto *bridge = static_cast<ExecuteBridge *>(ctx);
    try {
        return bridge->cancelled() ? 1 : 0;
    } catch (...) {
        bridge->recordCode(IR_COMPUTATION_FAILED);
        return 1; // fail closed: an unresolvable cancel probe stops the plugin
    }
}

void cbLogMessage(void *, int32_t level, const char *message) noexcept
{
    try {
    if (!message || !*message)
        return;
    const char *tag = "INFO";
    switch (level) {
    case IR_PLUGIN_LOG_DEBUG: tag = "DEBUG"; break;
    case IR_PLUGIN_LOG_WARN: tag = "WARN"; break;
    case IR_PLUGIN_LOG_ERROR: tag = "ERROR"; break;
    default: break;
    }
    std::fprintf(stderr, "[metric-host][%s] %s\n", tag, message);
    } catch (...) {
    }
}

int32_t validateInputView(const IRMetricHostInput &input, IRGeometry geometry,
                          std::string &why)
{
    const IRSlotView &view = input.view;
    if (view.slot_kind == IR_PLUGIN_SLOT_DRIFT_CONTEXT) {
        // Exactly the shape Recipe v2 hands to plugins: an opaque const IRGjbDriftContext with an
        // empty array/stamps/valid_bits view. Nothing else is accepted.
        if (view.opaque_data == nullptr ||
            view.opaque_byte_size != sizeof(IRGjbDriftContext)) {
            why = "drift_context must carry exactly sizeof(IRGjbDriftContext) opaque bytes";
            return IR_BAD_ARGUMENT;
        }
        if (reinterpret_cast<uintptr_t>(view.opaque_data) % alignof(IRGjbDriftContext) != 0) {
            why = "drift_context opaque_data is not aligned for IRGjbDriftContext";
            return IR_BAD_ARGUMENT;
        }
        if (view.array.data != nullptr || view.array.byte_size != 0 || view.array.data_type != 0 ||
            view.array.width != 0 || view.array.height != 0 || view.array.frames != 0 ||
            view.valid_bits != 0 || view.stamps != nullptr || input.stamp_capacity != 0) {
            why = "drift_context must not carry array data, stamps or valid_bits";
            return IR_BAD_ARGUMENT;
        }
        return IR_OK;
    }

    if (view.opaque_data != nullptr || view.opaque_byte_size != 0) {
        why = "inputs must not carry opaque_data";
        return IR_BAD_ARGUMENT;
    }
    if (view.array.data == nullptr) {
        why = "input array data is null";
        return IR_BAD_ARGUMENT;
    }
    if (view.array.width <= 0 || view.array.height <= 0) {
        why = "input width and height must be positive";
        return IR_BAD_ARGUMENT;
    }

    if (view.slot_kind == IR_PLUGIN_SLOT_BATCH) {
        if (view.array.width != geometry.width || view.array.height != geometry.height) {
            why = "input geometry does not match the run geometry";
            return IR_BAD_ARGUMENT;
        }
        // Packed RAW batches: U16 and U32 are the two wire formats Recipe v2 also accepts.
        uint64_t elementBytes = 0;
        switch (view.array.data_type) {
        case IR_TYPE_U16: elementBytes = sizeof(uint16_t); break;
        case IR_TYPE_U32: elementBytes = sizeof(uint32_t); break;
        default:
            why = "only U16/U32 packed batch inputs are supported by the standalone host";
            return IR_UNSUPPORTED;
        }
        if (reinterpret_cast<uintptr_t>(view.array.data) % elementBytes != 0) {
            why = std::string("input array data is not aligned for ") +
                  (view.array.data_type == IR_TYPE_U16 ? "U16" : "U32");
            return IR_BAD_ARGUMENT;
        }
        if (view.array.frames <= 0) {
            why = "input frames must be positive";
            return IR_BAD_ARGUMENT;
        }
        const int32_t maxBits = view.array.data_type == IR_TYPE_U16 ? 16 : 32;
        if (view.valid_bits < 0 || view.valid_bits > maxBits) {
            why = "input valid_bits must be within 0.." + std::to_string(maxBits);
            return IR_BAD_ARGUMENT;
        }
        if (view.stamps == nullptr) {
            why = "input stamps must not be null (frame metadata is borrowed)";
            return IR_BAD_ARGUMENT;
        }
        if (input.stamp_capacity < view.array.frames) {
            why = "input stamp_capacity is smaller than frames";
            return IR_BAD_ARGUMENT;
        }
        uint64_t count = 0;
        if (!checkedMul(static_cast<uint64_t>(view.array.width),
                        static_cast<uint64_t>(view.array.height), count) ||
            !checkedMul(count, static_cast<uint64_t>(view.array.frames), count) ||
            !checkedMul(count, elementBytes, count) || view.array.byte_size < count) {
            why = "input byte_size is smaller than frames*width*height*element_size";
            return IR_BAD_ARGUMENT;
        }
        return IR_OK;
    }

    // Derived arrays follow Recipe v2 semantics: one frame, no valid_bits, no stamps, no opaque.
    if (view.array.frames != 1 || view.valid_bits != 0 || view.stamps != nullptr ||
        input.stamp_capacity != 0) {
        why = "derived inputs must use frames=1, valid_bits=0 and no stamps";
        return IR_BAD_ARGUMENT;
    }
    if (view.slot_kind == IR_PLUGIN_SLOT_DOUBLE_MAP) {
        if (view.array.data_type != IR_TYPE_F64) {
            why = "double_map inputs must use IR_TYPE_F64";
            return IR_UNSUPPORTED;
        }
        if (reinterpret_cast<uintptr_t>(view.array.data) % alignof(double) != 0) {
            why = "double_map input data is not aligned for F64";
            return IR_BAD_ARGUMENT;
        }
        uint64_t bytes = 0;
        if (!checkedMul(static_cast<uint64_t>(view.array.width),
                        static_cast<uint64_t>(view.array.height), bytes) ||
            !checkedMul(bytes, sizeof(double), bytes) || view.array.byte_size < bytes) {
            why = "double_map byte_size is smaller than width*height*8";
            return IR_BAD_ARGUMENT;
        }
        return IR_OK;
    }
    if (view.slot_kind == IR_PLUGIN_SLOT_BYTE_MASK) {
        if (view.array.data_type != IR_TYPE_U8) {
            why = "byte_mask inputs must use IR_TYPE_U8";
            return IR_UNSUPPORTED;
        }
        uint64_t bytes = 0;
        if (!checkedMul(static_cast<uint64_t>(view.array.width),
                        static_cast<uint64_t>(view.array.height), bytes) ||
            view.array.byte_size < bytes) {
            why = "byte_mask byte_size is smaller than width*height";
            return IR_BAD_ARGUMENT;
        }
        return IR_OK;
    }
    why = "input slot kind is not supported by the standalone host";
    return IR_UNSUPPORTED;
}

bool rangesOverlap(const void *a, uint64_t aBytes, const void *b, uint64_t bBytes) noexcept
{
    if (aBytes == 0 || bBytes == 0)
        return false;
    const auto a0 = reinterpret_cast<uintptr_t>(a);
    const auto b0 = reinterpret_cast<uintptr_t>(b);
    if (a0 > UINTPTR_MAX - aBytes || b0 > UINTPTR_MAX - bBytes)
        return true; // treat address-space wrap as a conflict
    return a0 < b0 + bBytes && b0 < a0 + aBytes;
}

} // namespace

extern "C" {

int32_t IR_MetricHostOpen(const IRMetricHostOptions *options, IRMetricHost **outHost,
                          char *err, int32_t errBytes) noexcept
{
    return ir::api::guarded(err, errBytes, [&] {
        if (outHost == nullptr)
            throw ir::api::Error(IR_NULL_POINTER, "output host must not be null");
        *outHost = nullptr; // initialise as soon as it is writable
        if (options == nullptr)
            throw ir::api::Error(IR_NULL_POINTER, "options must not be null");
        if (options->struct_size < static_cast<int32_t>(sizeof(IRMetricHostOptions)))
            throw ir::api::Error(IR_BAD_ARGUMENT, "IRMetricHostOptions.struct_size is too small");
        if (options->plugin_utf8_path == nullptr || options->plugin_utf8_path[0] == '\0')
            throw ir::api::Error(IR_BAD_ARGUMENT, "plugin_utf8_path must be a non-empty UTF-8 path");

        auto host = std::make_unique<IRMetricHost>();
        std::string loadError;
        const int32_t status =
            host->library.loadLibraryFile(pathFromUtf8(options->plugin_utf8_path), &loadError);
        if (status != IR_OK)
            throw ir::api::Error(status, loadError);
        *outHost = host.release();
    });
}

void IR_MetricHostClose(IRMetricHost *host) noexcept
{
    try {
        delete host;
    } catch (...) {
        // C ABI close is no-throw: the process-wide loader cache retains module ownership.
    }
}

int32_t IR_MetricHostRun(IRMetricHost *host, const IRMetricHostRunOptions *options,
                         IRMetricHostRunResult *result, char *err, int32_t errBytes) noexcept
{
    return ir::api::guarded(err, errBytes, [&] {
        if (result == nullptr)
            throw ir::api::Error(IR_NULL_POINTER, "result must not be null");
        if (result->struct_size < static_cast<int32_t>(sizeof(IRMetricHostRunResult)))
            throw ir::api::Error(IR_BAD_ARGUMENT,
                                 "IRMetricHostRunResult.struct_size is too small");
        // Counters are initialised before any other failure so a failed call can never report a
        // previous success.
        *result = IRMetricHostRunResult{result->struct_size, 0, 0, 0, 0};

        if (host == nullptr || options == nullptr)
            throw ir::api::Error(IR_NULL_POINTER, "host/options must not be null");

        if (options->struct_size < static_cast<int32_t>(sizeof(IRMetricHostRunOptions)))
            throw ir::api::Error(IR_BAD_ARGUMENT, "IRMetricHostRunOptions.struct_size is too small");
        if (options->method_name == nullptr || options->method_name[0] == '\0')
            throw ir::api::Error(IR_BAD_ARGUMENT, "method_name must not be empty");
        if (options->inputs == nullptr && options->input_count != 0)
            throw ir::api::Error(IR_BAD_ARGUMENT, "inputs is null but input_count != 0");
        if (options->maps == nullptr && options->map_capacity != 0)
            throw ir::api::Error(IR_BAD_ARGUMENT, "maps is null but map_capacity != 0");
        if (options->masks == nullptr && options->mask_capacity != 0)
            throw ir::api::Error(IR_BAD_ARGUMENT, "masks is null but mask_capacity != 0");
        if (options->scalars == nullptr && options->scalar_capacity != 0)
            throw ir::api::Error(IR_BAD_ARGUMENT, "scalars is null but scalar_capacity != 0");
        if (options->geometry.width <= 0 || options->geometry.height <= 0)
            throw ir::api::Error(IR_BAD_ARGUMENT, "run geometry must be positive");

        std::lock_guard<std::mutex> lock(host->runMutex);

        if (options->is_cancelled != nullptr && options->is_cancelled(options->cancel_ctx) != 0)
            throw ir::api::Error(IR_CANCELLED, "cancelled before prepare");

        const auto metric = host->library.findMetric(options->method_name);
        if (!metric.has_value())
            throw ir::api::Error(IR_BAD_ARGUMENT,
                                 std::string("plugin method is not loaded: ") + options->method_name);

        std::map<std::string, CallInput, std::less<>> inputs;
        for (uint32_t i = 0; i < options->input_count; ++i) {
            const IRMetricHostInput &input = options->inputs[i];
            if (input.struct_size < static_cast<int32_t>(sizeof(IRMetricHostInput)) ||
                input.io_key == nullptr || input.io_key[0] == '\0')
                throw ir::api::Error(IR_BAD_ARGUMENT, "input entry is invalid");
            std::string why;
            const int32_t status = validateInputView(input, options->geometry, why);
            if (status != IR_OK)
                throw ir::api::Error(status, std::string("input '") + input.io_key + "': " + why);
            if (!inputs.emplace(input.io_key, CallInput{&input, input.view}).second)
                throw ir::api::Error(IR_BAD_ARGUMENT,
                                     std::string("duplicate input key: ") + input.io_key);
        }

        std::map<std::string, CallMap, std::less<>> maps;
        std::vector<std::pair<const void *, uint64_t>> mapRanges;
        mapRanges.reserve(options->map_capacity);
        for (uint32_t i = 0; i < options->map_capacity; ++i) {
            IRMetricHostMap &map = options->maps[i];
            if (map.io_key == nullptr || map.io_key[0] == '\0' || map.data == nullptr ||
                map.width <= 0 || map.height <= 0)
                throw ir::api::Error(IR_BAD_ARGUMENT, "output buffer entry is invalid");
            if (reinterpret_cast<uintptr_t>(map.data) % alignof(double) != 0)
                throw ir::api::Error(IR_BAD_ARGUMENT,
                                     std::string("output buffer '") + map.io_key +
                                         "' is not aligned for double");
            uint64_t bytes = 0;
            if (!checkedMul(static_cast<uint64_t>(map.width),
                            static_cast<uint64_t>(map.height), bytes) ||
                !checkedMul(bytes, sizeof(double), bytes))
                throw ir::api::Error(IR_BAD_ARGUMENT,
                                     std::string("output buffer '") + map.io_key +
                                         "' size overflows");
            if (map.byte_capacity < bytes)
                throw ir::api::Error(IR_BAD_ARGUMENT,
                                     std::string("output buffer '") + map.io_key +
                                         "' byte_capacity is smaller than width*height*8");
            if (!maps.emplace(map.io_key, CallMap{&map}).second)
                throw ir::api::Error(IR_BAD_ARGUMENT,
                                     std::string("duplicate output buffer key: ") + map.io_key);
            mapRanges.emplace_back(map.data, bytes);
        }
        std::map<std::string, CallMask, std::less<>> masks;
        std::vector<std::pair<const void *, uint64_t>> maskRanges;
        maskRanges.reserve(options->mask_capacity);
        for (uint32_t i = 0; i < options->mask_capacity; ++i) {
            IRMetricHostMask &mask = options->masks[i];
            if (mask.io_key == nullptr || mask.io_key[0] == '\0' || mask.data == nullptr ||
                mask.width <= 0 || mask.height <= 0)
                throw ir::api::Error(IR_BAD_ARGUMENT, "output mask entry is invalid");
            uint64_t bytes = 0;
            if (!checkedMul(static_cast<uint64_t>(mask.width),
                            static_cast<uint64_t>(mask.height), bytes))
                throw ir::api::Error(IR_BAD_ARGUMENT,
                                     std::string("output mask '") + mask.io_key +
                                         "' size overflows");
            if (mask.byte_capacity < bytes)
                throw ir::api::Error(IR_BAD_ARGUMENT,
                                     std::string("output mask '") + mask.io_key +
                                         "' byte_capacity is smaller than width*height");
            if (!masks.emplace(mask.io_key, CallMask{&mask}).second)
                throw ir::api::Error(IR_BAD_ARGUMENT,
                                     std::string("duplicate output mask key: ") + mask.io_key);
            maskRanges.emplace_back(mask.data, bytes);
        }

        // Every write range (map data, scalar cells) must be disjoint from every other write
        // range and from all host-visible protected memory: the run/options/result structs, the
        // caller's input/map/scalar arrays, input frame data and the borrowed stamps. Otherwise a
        // plugin could "succeed" while overwriting another result, its own input metadata, or the
        // descriptor memory used to publish the result.
        std::vector<std::pair<const void *, uint64_t>> protectedRanges;
        protectedRanges.emplace_back(options, sizeof(IRMetricHostRunOptions));
        protectedRanges.emplace_back(result, sizeof(IRMetricHostRunResult));
        if (options->inputs != nullptr)
            protectedRanges.emplace_back(options->inputs,
                                         static_cast<uint64_t>(options->input_count) *
                                             sizeof(IRMetricHostInput));
        if (options->maps != nullptr)
            protectedRanges.emplace_back(options->maps,
                                         static_cast<uint64_t>(options->map_capacity) *
                                             sizeof(IRMetricHostMap));
        // Scalar entries are partially writable: ``value`` is the publish target, while
        // ``io_key``/``unit`` must stay intact. Protect the struct around ``value`` only.
        for (uint32_t i = 0; i < options->scalar_capacity; ++i) {
            const auto *entry = reinterpret_cast<const unsigned char *>(&options->scalars[i]);
            const size_t valueOffset = offsetof(IRMetricHostScalar, value);
            protectedRanges.emplace_back(entry, static_cast<uint64_t>(valueOffset));
            protectedRanges.emplace_back(entry + valueOffset + sizeof(double),
                                         static_cast<uint64_t>(
                                             sizeof(IRMetricHostScalar) - valueOffset -
                                             sizeof(double)));
        }
        for (uint32_t i = 0; i < options->input_count; ++i) {
            const IRMetricHostInput &input = options->inputs[i];
            protectedRanges.emplace_back(input.view.array.data,
                                         static_cast<uint64_t>(input.view.array.byte_size));
            protectedRanges.emplace_back(input.view.stamps,
                                         static_cast<uint64_t>(input.view.array.frames) *
                                             sizeof(IRFrameStamp));
            if (input.view.opaque_data != nullptr)
                protectedRanges.emplace_back(input.view.opaque_data,
                                             static_cast<uint64_t>(input.view.opaque_byte_size));
        }
        std::vector<std::pair<const void *, uint64_t>> writeRanges = mapRanges;
        writeRanges.insert(writeRanges.end(), maskRanges.begin(), maskRanges.end());
        for (uint32_t i = 0; i < options->scalar_capacity; ++i)
            writeRanges.emplace_back(&options->scalars[i].value, sizeof(double));

        for (size_t i = 0; i < writeRanges.size(); ++i) {
            for (size_t j = i + 1; j < writeRanges.size(); ++j) {
                if (rangesOverlap(writeRanges[i].first, writeRanges[i].second,
                                  writeRanges[j].first, writeRanges[j].second))
                    throw ir::api::Error(IR_BAD_ARGUMENT,
                                         "output write ranges overlap each other");
            }
            for (const auto &protectedRange : protectedRanges) {
                if (rangesOverlap(writeRanges[i].first, writeRanges[i].second,
                                  protectedRange.first, protectedRange.second))
                    throw ir::api::Error(IR_BAD_ARGUMENT,
                                         "output write range overlaps host-owned memory");
            }
        }

        std::map<std::string, CallScalar, std::less<>> scalars;
        for (uint32_t i = 0; i < options->scalar_capacity; ++i) {
            IRMetricHostScalar &scalar = options->scalars[i];
            if (scalar.io_key == nullptr || scalar.io_key[0] == '\0')
                throw ir::api::Error(IR_BAD_ARGUMENT, "scalar output entry is invalid");
            if (!scalars.emplace(scalar.io_key, CallScalar{&scalar, {}}).second)
                throw ir::api::Error(IR_BAD_ARGUMENT,
                                     std::string("duplicate scalar key: ") + scalar.io_key);
        }

        const std::string method = options->method_name;
        const std::string params =
            (options->params_json != nullptr && options->params_json[0] != '\0')
                ? std::string(options->params_json)
                : std::string("{}");

        PrepareBridge prepare(inputs, maps, masks, scalars, method);
        char pluginErr[1024]{};
        int32_t status = IR_COMPUTATION_FAILED;
        try {
            status = metric->descriptor->prepare(prepare.vtable(), params.c_str(), pluginErr,
                                                 static_cast<int32_t>(sizeof(pluginErr)));
        } catch (...) {
            throw ir::api::Error(IR_COMPUTATION_FAILED,
                                 "unhandled C++ exception escaped plugin prepare()");
        }
        pluginErr[sizeof(pluginErr) - 1] = '\0';
        if (prepare.firstError() != IR_OK)
            throw ir::api::Error(prepare.firstError(),
                                 prepare.lastError().empty()
                                     ? std::string("host callback failed in prepare")
                                     : prepare.lastError());
        if (status != IR_OK)
            throw ir::api::Error(status, pluginErr[0] != '\0'
                                             ? std::string(pluginErr)
                                             : std::string("plugin prepare() failed"));
        status = prepare.validateCoverage();
        if (status != IR_OK)
            throw ir::api::Error(status, prepare.lastError().empty()
                                             ? std::string("prepare coverage mismatch")
                                             : prepare.lastError());

        const uint64_t budget = options->max_bytes == 0 ? kDefaultMaxBytes : options->max_bytes;
        uint64_t totalBytes = 0;
        for (const auto &[key, entry] : maps) {
            (void)key;
            if (entry.map == nullptr)
                continue;
            uint64_t bytes = 0;
            if (!checkedMul(static_cast<uint64_t>(entry.map->width),
                            static_cast<uint64_t>(entry.map->height), bytes) ||
                !checkedMul(bytes, sizeof(double), bytes) ||
                totalBytes > std::numeric_limits<uint64_t>::max() - bytes)
                throw ir::api::Error(IR_BAD_ARGUMENT, "output buffers exceed max_bytes");
            totalBytes += bytes;
        }
        for (const auto &[key, entry] : masks) {
            (void)key;
            if (entry.mask == nullptr)
                continue;
            uint64_t bytes = 0;
            if (!checkedMul(static_cast<uint64_t>(entry.mask->width),
                            static_cast<uint64_t>(entry.mask->height), bytes) ||
                totalBytes > std::numeric_limits<uint64_t>::max() - bytes)
                throw ir::api::Error(IR_BAD_ARGUMENT, "output buffers exceed max_bytes");
            totalBytes += bytes;
        }
        if (totalBytes > budget)
            throw ir::api::Error(IR_BAD_ARGUMENT, "output buffers exceed max_bytes");

        ExecuteBridge execute(inputs, maps, masks, scalars, *options, budget);
        pluginErr[0] = '\0';
        status = IR_COMPUTATION_FAILED;
        try {
            status = metric->descriptor->execute(execute.vtable(), options->geometry,
                                                 params.c_str(), pluginErr,
                                                 static_cast<int32_t>(sizeof(pluginErr)));
        } catch (...) {
            throw ir::api::Error(IR_COMPUTATION_FAILED,
                                 "unhandled C++ exception escaped plugin execute()");
        }
        pluginErr[sizeof(pluginErr) - 1] = '\0';

        if (execute.firstError() != IR_OK)
            throw ir::api::Error(execute.firstError(),
                                 execute.lastError().empty()
                                     ? std::string("host callback failed in execute")
                                     : execute.lastError());
        const bool wasCancelled =
            options->is_cancelled != nullptr && options->is_cancelled(options->cancel_ctx) != 0;
        if (status == IR_CANCELLED || wasCancelled)
            throw ir::api::Error(IR_CANCELLED, pluginErr[0] != '\0' ? std::string(pluginErr)
                                                                    : std::string("cancelled"));
        if (status != IR_OK)
            throw ir::api::Error(status, pluginErr[0] != '\0' ? std::string(pluginErr)
                                                             : std::string("plugin execute() failed"));

        for (const auto &[key, entry] : maps) {
            (void)entry;
            if (!execute.hasAllocated(key))
                throw ir::api::Error(IR_COMPUTATION_FAILED,
                                     std::string("plugin did not allocate bound output '") + key +
                                         "'");
        }
        for (const auto &[key, entry] : masks) {
            (void)entry;
            if (!execute.hasAllocatedMask(key))
                throw ir::api::Error(IR_COMPUTATION_FAILED,
                                     std::string("plugin did not allocate bound mask '") + key +
                                         "'");
        }
        for (const auto &[suffix, _] : prepare.declaredScalars()) {
            if (!execute.wasEmitted(suffix))
                throw ir::api::Error(IR_COMPUTATION_FAILED,
                                     std::string("plugin did not emit declared scalar '") +
                                         suffix + "'");
        }

        execute.publish(*result);
    });
}

} // extern "C"

#pragma once

#include "plugin_loader.h"
#include "station/procedures/metric_registry.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ir::plugins {

struct PluginStepBinding {
    std::map<std::string, std::pair<std::string, ir::procedures::recipe::SlotKind>, std::less<>> inputs;
    std::map<std::string, std::pair<std::string, ir::procedures::recipe::SlotKind>, std::less<>> outputs;
    std::vector<ir::procedures::recipe::MetricOutput> scalarOutputs;
};

class PluginMetricProvider final {
public:
    int32_t loadConfiguredPaths(const std::vector<std::string> &utf8Paths, std::string *errOut);
    bool handlesMethod(std::string_view methodName) const noexcept;
    ir::procedures::recipe::AnalysisStep prepareMetric(
        ir::procedures::recipe::StepRef ref,
        const std::string &stepName,
        const std::string &method,
        int32_t reqVersion,
        const ir::procedures::recipe::Json &fields,
        const std::string &path,
        std::map<std::string, ir::procedures::recipe::SlotKind> &knownSlots) const;

    static bool isValidPluginMethodName(std::string_view methodName) noexcept;

private:
    PluginLibrary library_;
};

} // namespace ir::plugins

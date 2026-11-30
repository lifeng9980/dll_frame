#pragma once

#include "IR_plugin_abi.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ir::plugins {

struct LibraryHandle;

/* One validated plugin method registration. The loader owns discovery, descriptor validation and
 * the process-wide library cache; nothing in this header depends on Recipe/station types, so an
 * independent (non-Recipe) host can reuse exactly the same loading and validation path. */
struct LoadedMetricPlugin {
    std::shared_ptr<LibraryHandle> library;
    const IRMetricPlugin *descriptor{nullptr};
    std::string pluginId;
    std::string methodName;
    std::string pluginFile;
};

class PluginLibrary final {
public:
    /* Loads every configured path: directories are scanned for plugin libraries, files must export
     * the query symbol. Duplicate method names across the registry are rejected. */
    int32_t loadConfiguredPaths(const std::vector<std::string> &utf8Paths, std::string *errOut);
    /* Explicit single-library load requiring ir_plugin_query. */
    int32_t loadLibraryFile(const std::filesystem::path &libraryPath, std::string *errOut);

    std::optional<LoadedMetricPlugin> findMetric(std::string_view methodName) const;
    static bool isValidMethodName(std::string_view methodName) noexcept;

private:
    int32_t loadDirectory(const std::filesystem::path &pluginDir, std::string *errOut);
    int32_t loadLibrary(const std::filesystem::path &libraryPath, bool requireQuerySymbol,
                        std::string *errOut);
    std::unordered_map<std::string, LoadedMetricPlugin> metrics_;
};

} // namespace ir::plugins

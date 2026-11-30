#include "plugin_loader.h"

#include "api_common.h"
#include "utf8_path.h"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <set>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace ir::plugins {

struct LibraryHandle {
#if defined(_WIN32)
    HMODULE native{nullptr};
#else
    void *native{nullptr};
#endif
    std::string utf8Path;

    ~LibraryHandle()
    {
        if (native != nullptr) {
#if defined(_WIN32)
            FreeLibrary(native);
#else
            dlclose(native);
#endif
            native = nullptr;
        }
    }
};

namespace {

using ir::utf8::pathFromUtf8;
using ir::utf8::pathToUtf8;

void setError(std::string *errOut, std::string msg)
{
    if (errOut != nullptr)
        *errOut = std::move(msg);
}

bool isNonEmptyCString(const char *s) noexcept
{
    return s != nullptr && s[0] != '\0';
}

struct NativeLibraryCache {
    std::mutex mutex;
    std::unordered_map<std::string, std::shared_ptr<LibraryHandle>> handles;
};

NativeLibraryCache &nativeLibraryCache()
{
    // 进程级常驻缓存：避免进程退出时在 Loader Lock 内触发 FreeLibrary 死锁。
    static auto *cache = new NativeLibraryCache();
    return *cache;
}

std::shared_ptr<LibraryHandle> findCachedNativeLibrary(const std::string &targetUtf8)
{
    auto &cache = nativeLibraryCache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    if (const auto it = cache.handles.find(targetUtf8); it != cache.handles.end())
        return it->second;
    return nullptr;
}

std::shared_ptr<LibraryHandle> openNativeLibrary(
    const std::filesystem::path &targetPath,
    const std::string &targetUtf8,
    std::string *errOut)
{
    auto handle = std::make_shared<LibraryHandle>();
    handle->utf8Path = targetUtf8;
#if defined(_WIN32)
    const DWORD flags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
    handle->native = LoadLibraryExW(targetPath.c_str(), nullptr, flags);
    if (handle->native == nullptr) {
        const std::error_code error(static_cast<int>(GetLastError()), std::system_category());
        setError(errOut, "Failed to load plugin library '" + targetUtf8 + "': " +
                             utf8::systemErrorText(error));
        return nullptr;
    }
#else
    dlerror();
    handle->native = dlopen(targetUtf8.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (handle->native == nullptr) {
        const char *dlErr = dlerror();
        setError(errOut, "Failed to load plugin library '" + targetUtf8 + "': " +
                             (dlErr ? dlErr : "unknown dlopen error"));
        return nullptr;
    }
#endif
    return handle;
}

std::shared_ptr<LibraryHandle> cacheNativeLibrary(
    const std::string &targetUtf8, const std::shared_ptr<LibraryHandle> &handle)
{
    auto &cache = nativeLibraryCache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    return cache.handles.try_emplace(targetUtf8, handle).first->second;
}

bool isPluginFileExtension(const std::filesystem::path &p)
{
    std::string ext = pathToUtf8(p.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
#if defined(_WIN32)
    return ext == ".dll";
#else
    return ext == ".so";
#endif
}

bool isValidIdentifierSegment(std::string_view seg) noexcept
{
    if (seg.empty())
        return false;
    const unsigned char first = static_cast<unsigned char>(seg.front());
    if (!(std::isalpha(first) || first == '_'))
        return false;
    for (unsigned char c : seg) {
        if (!(std::isalnum(c) || c == '_' || c == '-'))
            return false;
    }
    return true;
}

int32_t validateDescriptor(const IRMetricPlugin &desc, std::string *errOut)
{
    if (desc.abi_version != IR_PLUGIN_ABI_VERSION) {
        setError(errOut, "Unsupported plugin ABI version " + std::to_string(desc.abi_version) +
                             " (expected " + std::to_string(IR_PLUGIN_ABI_VERSION) + ")");
        return IR_UNSUPPORTED;
    }
    if (!isNonEmptyCString(desc.plugin_id)) {
        setError(errOut, "Plugin descriptor has empty plugin_id");
        return IR_BAD_ARGUMENT;
    }
    if (!isNonEmptyCString(desc.method_name) ||
        !PluginLibrary::isValidMethodName(desc.method_name)) {
        setError(errOut, std::string("Invalid plugin method_name (expected 'plugin:<ns>.<name>'): ") +
                             (desc.method_name ? desc.method_name : "(null)"));
        return IR_BAD_ARGUMENT;
    }
    if (desc.prepare == nullptr || desc.execute == nullptr) {
        setError(errOut, std::string("Plugin descriptor missing prepare/execute callback: ") +
                             desc.method_name);
        return IR_BAD_ARGUMENT;
    }
    return IR_OK;
}

} // namespace

bool PluginLibrary::isValidMethodName(std::string_view methodName) noexcept
{
    constexpr std::string_view prefix = "plugin:";
    if (methodName.size() <= prefix.size() || methodName.substr(0, prefix.size()) != prefix)
        return false;
    const std::string_view rest = methodName.substr(prefix.size());
    const size_t dotPos = rest.find('.');
    if (dotPos == std::string_view::npos || rest.find('.', dotPos + 1) != std::string_view::npos)
        return false;
    return isValidIdentifierSegment(rest.substr(0, dotPos)) &&
           isValidIdentifierSegment(rest.substr(dotPos + 1));
}

int32_t PluginLibrary::loadLibrary(const std::filesystem::path &libraryPath,
                                          bool requireQuerySymbol, std::string *errOut)
{
    std::error_code ec;
    const auto absPath = std::filesystem::absolute(libraryPath, ec);
    if (ec) {
        setError(errOut, "Cannot resolve absolute plugin path: " + pathToUtf8(libraryPath));
        return IR_IO_ERROR;
    }
    const auto canonicalPath = std::filesystem::weakly_canonical(absPath, ec);
    const auto &targetPath = ec ? absPath : canonicalPath;
    const std::string targetUtf8 = pathToUtf8(targetPath);

    if (!std::filesystem::is_regular_file(targetPath, ec)) {
        setError(errOut, "Plugin library file not found: " + targetUtf8);
        return IR_IO_ERROR;
    }

    auto lib = findCachedNativeLibrary(targetUtf8);
    const bool fromCache = (lib != nullptr);
    if (!lib) {
        lib = openNativeLibrary(targetPath, targetUtf8, errOut);
        if (!lib)
            return IR_IO_ERROR;
    }

#if defined(_WIN32)
    const auto rawSym = GetProcAddress(lib->native, IR_PLUGIN_QUERY_SYMBOL);
#else
    const auto rawSym = dlsym(lib->native, IR_PLUGIN_QUERY_SYMBOL);
#endif
    if (rawSym == nullptr) {
        if (!requireQuerySymbol) {
            if (!fromCache)
                cacheNativeLibrary(targetUtf8, lib);
            return IR_OK;
        }
        setError(errOut, "Plugin missing symbol '" IR_PLUGIN_QUERY_SYMBOL "': " + targetUtf8);
        return IR_UNSUPPORTED;
    }
    const auto queryFn = reinterpret_cast<IRPluginQueryFn>(rawSym);

    const IRMetricPlugin *list = nullptr;
    uint32_t count = 0;
    int32_t queryStatus = IR_COMPUTATION_FAILED;
    try {
        queryStatus = queryFn(&list, &count);
    } catch (...) {
        setError(errOut, "Unhandled C++ exception inside " IR_PLUGIN_QUERY_SYMBOL " of " + targetUtf8);
        return IR_COMPUTATION_FAILED;
    }
    if (queryStatus != IR_OK) {
        setError(errOut, std::string(IR_PLUGIN_QUERY_SYMBOL) + " failed with status " +
                             std::to_string(queryStatus) + " in " + targetUtf8);
        return queryStatus;
    }
    if (list == nullptr || count == 0) {
        setError(errOut, "Plugin exported zero descriptors: " + targetUtf8);
        return IR_BAD_ARGUMENT;
    }

    std::vector<LoadedMetricPlugin> candidateEntries;
    candidateEntries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const IRMetricPlugin &desc = list[i];
        std::string descErr;
        const int32_t descStatus = validateDescriptor(desc, &descErr);
        if (descStatus != IR_OK) {
            setError(errOut, targetUtf8 + " [" + std::to_string(i) + "]: " + descErr);
            return descStatus;
        }
        LoadedMetricPlugin entry;
        entry.library = lib;
        entry.descriptor = &desc;
        entry.pluginId = desc.plugin_id;
        entry.methodName = desc.method_name;
        entry.pluginFile = pathToUtf8(targetPath.filename());
        candidateEntries.push_back(std::move(entry));
    }

    std::set<std::string> candidateNames;
    for (const auto &entry : candidateEntries) {
        if (metrics_.find(entry.methodName) != metrics_.end() ||
            !candidateNames.insert(entry.methodName).second) {
            setError(errOut, "Duplicate plugin method name: " + entry.methodName);
            return IR_BAD_ARGUMENT;
        }
    }
    if (!fromCache)
        lib = cacheNativeLibrary(targetUtf8, lib);
    for (auto &entry : candidateEntries) {
        entry.library = lib;
        metrics_.emplace(entry.methodName, std::move(entry));
    }
    return IR_OK;
}

int32_t PluginLibrary::loadLibraryFile(const std::filesystem::path &libraryPath,
                                      std::string *errOut)
{
    return loadLibrary(libraryPath, true, errOut);
}

int32_t PluginLibrary::loadDirectory(const std::filesystem::path &pluginDir, std::string *errOut)
{
    std::error_code ec;
    if (!std::filesystem::is_directory(pluginDir, ec)) {
        setError(errOut, "Plugin directory not found: " + pathToUtf8(pluginDir));
        return IR_IO_ERROR;
    }

    std::vector<std::filesystem::path> files;
    for (const auto &entry : std::filesystem::directory_iterator(pluginDir, ec)) {
        if (ec) {
            setError(errOut, "Failed iterating plugin directory: " + pathToUtf8(pluginDir));
            return IR_IO_ERROR;
        }
        if (entry.is_regular_file(ec) && isPluginFileExtension(entry.path()))
            files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());

    for (const auto &file : files) {
        const int32_t st = loadLibrary(file, false, errOut);
        if (st != IR_OK)
            return st;
    }
    return IR_OK;
}

int32_t PluginLibrary::loadConfiguredPaths(const std::vector<std::string> &utf8Paths,
                                           std::string *errOut)
{
    for (const auto &rawPath : utf8Paths) {
        const std::filesystem::path p = pathFromUtf8(rawPath);
        std::error_code ec;
        if (std::filesystem::is_directory(p, ec)) {
            const int32_t st = loadDirectory(p, errOut);
            if (st != IR_OK)
                return st;
        } else if (std::filesystem::is_regular_file(p, ec)) {
            const int32_t st = loadLibraryFile(p, errOut);
            if (st != IR_OK)
                return st;
        } else {
            setError(errOut, "Configured plugin path does not exist: " + rawPath);
            return IR_IO_ERROR;
        }
    }
    return IR_OK;
}

std::optional<LoadedMetricPlugin> PluginLibrary::findMetric(std::string_view methodName) const
{
    const auto it = metrics_.find(std::string(methodName));
    if (it == metrics_.end())
        return std::nullopt;
    return it->second;
}

} // namespace ir::plugins

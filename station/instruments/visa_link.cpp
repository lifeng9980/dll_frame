#include "asio_link.h"
#include "api_common.h"
#include "utf8_path.h"

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <map>
#include <mutex>
#include <vector>

namespace ir::transport {
namespace {
using api::Error;
using api::require;

// VISA 64-bit C ABI, kept private so the NI development kit is optional.
using Status = int32_t;
using Object = uint32_t;
#ifdef IR_VISA_TEST_OVERRIDE
// Test-only canary: this literal exists only in binaries compiled with IR_VISA_TEST_OVERRIDE, so
// sdk_tests/visa_link_test.cpp can prove that a shipped IR_station.dll never carries the seam.
constexpr const char *TestSeamCanary = "IR_VISA_TEST_OVERRIDE:test-seam";
std::wstring &testVisaRuntimePath()
{
    static std::wstring path;
    return path;
}
#endif
constexpr Status VisaTimeout = -1073807339;
// VI_SUCCESS_SYNC (VPP-4.3): the operation completed synchronously. The runtime still queues the
// I/O completion event for it, so the host keeps the uniform "wait for the event" path.
constexpr Status VisaSuccessSync = 0x3fff009b;
constexpr Status VisaLocked = -1073807345;
constexpr Status VisaBusy = -1073807246;
constexpr Status VisaMaxCount = 0x3fff0006;
constexpr uint32_t IoCompletion = 0x3fff2009;
constexpr uint32_t TimeoutAttribute = 0x3fff001a;
constexpr uint32_t StatusAttribute = 0x3fff4025;
constexpr uint32_t CountAttribute64 = 0x3fff4028;

void check(Status status, const char *operation)
{
    if (status >= 0) return;
    const auto code = status == VisaTimeout ? IR_TIMEOUT :
                      (status == VisaLocked || status == VisaBusy) ? IR_BUSY : IR_IO_ERROR;
    throw Error(code, std::string(operation) + " returned VISA status " + std::to_string(status));
}

uint32_t remaining(Deadline deadline)
{
    const auto now = std::chrono::steady_clock::now();
    waitUntil(now); // Check the procedure's cancellation predicate.
    require(now < deadline, IR_TIMEOUT, "VISA operation timed out");
    return static_cast<uint32_t>(std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count());
}

/**
 * Process-level ownership of VISA resources, keyed by ``lowercaseAscii(resource)`` exactly like the
 * device endpoint key (``device_api.cpp`` builds ``"visa:" + lowercaseAscii(options.visaResource)``).
 * No vendor-specific alias guessing happens here; only that ASCII normalization is applied.
 *
 * States per key:
 *   (absent)  -> free
 *   active    -> a link is currently open (claim); a second open of the same key fails as IR_BUSY
 *   quarantined -> a teardown could not be proven; permanently refuses until the process restarts
 *
 * ADR-01: the key is registered on the normal open path (that claim may allocate, before any VISA
 * session exists). A normal close or a failed open releases the key again; only quarantine keeps it.
 * The failure path only *marks* an existing entry: marking never allocates and never calls into the
 * runtime while the registry lock is held, so the unproven SessionState can stay alive safely.
 */
class QuarantineRegistry {
public:
    enum class Claim {
        ok,
        busy,
        quarantined
    };

    static QuarantineRegistry &instance()
    {
        static auto *registry = new QuarantineRegistry();
        return *registry;
    }

    /** Normal open path: takes the active claim or reports why it cannot. */
    Claim claim(std::string_view key)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(key);
        if (it != entries_.end())
            return it->second ? Claim::quarantined : Claim::busy;
        entries_.try_emplace(std::string(key), false);
        return Claim::ok;
    }

    /** Normal teardown path: frees an active claim; a quarantined key stays forever. */
    void release(std::string_view key) noexcept
    {
        try
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = entries_.find(key);
            if (it != entries_.end() && !it->second)
                entries_.erase(it);
        }
        catch (...)
        {
            // Nothing is freed here; the caller already finished its own teardown.
        }
    }

    /** Failure path: marks the existing active claim as permanently quarantined. */
    void quarantine(std::string_view key) noexcept
    {
        try
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = entries_.find(key);
            if (it != entries_.end())
                it->second = true;
        }
        catch (...)
        {
            // The caller keeps the unproven state block alive either way; never free it here.
        }
    }

private:
    std::mutex mutex_;
    std::map<std::string, bool, std::less<>> entries_; // value: quarantined?
};

HMODULE loadVisaModule()
{
#ifdef IR_VISA_TEST_OVERRIDE
    // Test-only seam (see asio_link.h): IR_station.dll is never compiled with this override, so
    // production always resolves the NI-VISA runtime from System32 only. The test passes an
    // already anchored absolute path, so dependencies resolve next to the mock runtime.
    return testVisaRuntimePath().empty()
        ? nullptr
        : LoadLibraryExW(testVisaRuntimePath().c_str(), nullptr,
                         LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
#else
    return LoadLibraryExW(L"visa64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
#endif
}

template<typename... Args>
auto visaFunction(HMODULE module, const char *name)
{
    require(module != nullptr, IR_UNSUPPORTED,
            std::string("VISA transport requires the Windows x64 NI-VISA runtime (visa64.dll)")
#ifdef IR_VISA_TEST_OVERRIDE
                + " [" + TestSeamCanary + "]"
#endif
    );
    auto address = GetProcAddress(module, name);
    require(address != nullptr, IR_UNSUPPORTED, std::string("VISA runtime is missing ") + name);
    return reinterpret_cast<Status(WINAPI *)(Args...)>(address);
}

/**
 * Everything one request hands to the runtime, allocated once when the link is created.
 *
 * Quarantine means abandoning this block (unique_ptr::release): the module reference, the session
 * handles and the transfer buffers then stay alive for the rest of the process. The fail-closed
 * path first marks the pre-registered quarantine key (a bounded, allocation-free registry update
 * that performs no runtime call), then abandons this block, so it neither throws nor frees memory
 * the runtime may still write to.
 */
struct SessionState {
    HMODULE module{};
    Object manager{};
    Object device{};
    // Normalized registry key (lowercaseAscii of the resource given to openVisaLink).
    std::string resourceKey;
    std::vector<unsigned char> writeBuffer;
    std::vector<unsigned char> readBuffer = std::vector<unsigned char>(4096);
};

class VisaLink final : public ScpiLink {
    using AsyncIo = Status(WINAPI *)(Object, unsigned char *, uint32_t, Object *);
    using Close = Status(WINAPI *)(Object);
    std::unique_ptr<SessionState> state_{std::make_unique<SessionState>()};
    AsyncIo write_{};
    AsyncIo read_{};
    Close close_{};
    // True only after this link took the registry claim; a rejected open must not release a claim
    // owned by another link.
    bool claimed_{false};

    /** Refuses use after a quarantine or after a session-ending teardown. */
    SessionState &requireLiveState()
    {
        require(state_ != nullptr, IR_IO_ERROR,
                "VISA link was quarantined after an unprovable teardown; the session is not reusable");
        require(state_->device != 0, IR_IO_ERROR, "VISA session is closed; open a new link");
        return *state_;
    }

    uint64_t transfer(AsyncIo start, unsigned char *buffer, uint32_t size, Deadline deadline)
    {
        SessionState &state = requireLiveState();
        const auto set = visaFunction<Object, uint32_t, uintptr_t>(state.module, "viSetAttribute");
        const auto wait = visaFunction<Object, uint32_t, uint32_t, uint32_t *, Object *>(state.module, "viWaitOnEvent");
        const auto get = visaFunction<Object, uint32_t, void *>(state.module, "viGetAttribute");
        const auto terminate = visaFunction<Object, uint16_t, Object>(state.module, "viTerminate");
        check(set(state.device, TimeoutAttribute, remaining(deadline)), "viSetAttribute(timeout)");
        Object job{};
        // VI_SUCCESS_SYNC still queues the I/O completion event (IVI VPP-4.3 §6.1.17), so a
        // synchronous completion runs the same viWaitOnEvent + viGetAttribute path as an
        // asynchronous one instead of returning before the event is consumed. Job id and event are
        // not correlated here because the link is strict request/response: at most one job is in
        // flight per session, and every failed transfer closes its session (VPP-4.3 aborts that
        // session's pending I/O), so a stale event cannot reach a later transfer.
        check(start(state.device, buffer, size, &job), start == read_ ? "viReadAsync" : "viWriteAsync");
        Object event{};
        try {
            uint32_t type{};
            Status status;
            do {
                status = wait(state.device, IoCompletion, std::min(remaining(deadline), 25u), &type, &event);
            } while (status == VisaTimeout);
            check(status, "viWaitOnEvent");
            Status result{};
            uint64_t count{};
            check(get(event, StatusAttribute, &result), "viGetAttribute(status)");
            check(result, "VISA transfer");
            check(get(event, CountAttribute64, &count), "viGetAttribute(count)");
            require(count <= size, IR_IO_ERROR, "Invalid VISA transfer count");
            require(start != read_ || result != VisaMaxCount, IR_IO_ERROR, "VISA response exceeds buffer limit");
            close_(event);
            return count;
        } catch (...) {
            if (event) close_(event);
            // Fail closed: the link-owned buffers may only be reused or released once the runtime
            // proves the pending I/O is over. viTerminate aborts the exact job; a successful
            // viClose(session) aborts that session's pending I/O (VPP-4.3). If both fail, nothing
            // proves the runtime stopped touching the buffers, so the whole state block is
            // abandoned instead of freed.
            const bool jobAborted = job == 0 || terminate(state.device, 0, job) >= 0;
            const Status closeStatus = close_(state.device);
            if (closeStatus >= 0) {
                state.device = 0;
                throw;
            }
            // Mark the resource before abandoning the block: the registration already exists, so
            // this neither allocates nor calls into the runtime, and later opens of the same
            // resource fail closed instead of accumulating another leaked session per retry.
            QuarantineRegistry::instance().quarantine(state.resourceKey);
            (void)state_.release(); // The block simply stays alive; never free an unproven session.
            throw Error(IR_IO_ERROR,
                        std::string("VISA session teardown is unprovable (viTerminate ") +
                            (jobAborted ? "succeeded but viClose failed" : "failed") +
                            ", viClose returned " + std::to_string(closeStatus) +
                            "); session, module and transfer buffers quarantined");
        }
    }

public:
    ~VisaLink() override
    {
        if (!state_) return; // Quarantined: the state block and its registry key stay on purpose.
        SessionState &state = *state_;
        if (state.device != 0 && close_ != nullptr) close_(state.device);
        if (state.manager != 0 && close_ != nullptr) close_(state.manager);
        // Free this link's active claim (also covers a failed open after the claim). The registry
        // lock is never held across a runtime call, and this path performs no VISA call.
        if (claimed_)
            QuarantineRegistry::instance().release(state.resourceKey);
        if (state.module != nullptr) FreeLibrary(state.module);
    }

    void open(const std::string &resource, Deadline deadline)
    {
        SessionState &state = *state_;
        state.resourceKey = api::lowercaseAscii(resource);
        switch (QuarantineRegistry::instance().claim(state.resourceKey))
        {
        case QuarantineRegistry::Claim::ok:
            break;
        case QuarantineRegistry::Claim::busy:
            throw Error(IR_BUSY, "VISA resource '" + resource +
                                     "' already has an active session in this process");
        case QuarantineRegistry::Claim::quarantined:
            throw Error(IR_IO_ERROR,
                        "VISA resource '" + resource +
                            "' is quarantined after an unprovable teardown; this process refuses "
                            "it until restart, even if the instrument itself recovers");
        }
        claimed_ = true;
        state.module = loadVisaModule();
        write_ = visaFunction<Object, unsigned char *, uint32_t, Object *>(state.module, "viWriteAsync");
        read_ = visaFunction<Object, unsigned char *, uint32_t, Object *>(state.module, "viReadAsync");
        close_ = visaFunction<Object>(state.module, "viClose");
        const auto openManager = visaFunction<Object *>(state.module, "viOpenDefaultRM");
        const auto openResource = visaFunction<Object, const char *, uint32_t, uint32_t, Object *>(state.module, "viOpen");
        const auto enable = visaFunction<Object, uint32_t, uint16_t, uint32_t>(state.module, "viEnableEvent");
        check(openManager(&state.manager), "viOpenDefaultRM");
        check(openResource(state.manager, resource.c_str(), 1, remaining(deadline), &state.device), "viOpen");
        check(enable(state.device, IoCompletion, 1, 0), "viEnableEvent");
    }

    void discardSerialInput() override {}

    void writeAll(std::string_view bytes, Deadline deadline) override
    {
        SessionState &state = requireLiveState();
        std::vector<unsigned char> &buffer = state.writeBuffer;
        buffer.assign(bytes.begin(), bytes.end());
        require(transfer(write_, buffer.data(), static_cast<uint32_t>(buffer.size()), deadline) == buffer.size(),
                IR_IO_ERROR, "Incomplete VISA command write");
    }

    std::string readDelimited(char delimiter, Deadline deadline) override
    {
        SessionState &state = requireLiveState();
        std::vector<unsigned char> &buffer = state.readBuffer;
        const auto count = transfer(read_, buffer.data(), static_cast<uint32_t>(buffer.size()), deadline);
        std::string reply(reinterpret_cast<const char *>(buffer.data()), static_cast<size_t>(count));
        const auto end = reply.find(delimiter);
        if (end != std::string::npos)
            require(end + 1 == reply.size(), IR_IO_ERROR, "Unexpected data after VISA reply");
        return reply; // USB INSTR also supports end-of-message without LF.
    }
};
}

std::unique_ptr<ScpiLink> openVisaLink(const std::string &resource, Deadline deadline)
{
    auto link = std::make_unique<VisaLink>();
    link->open(resource, deadline);
    return link;
}

#ifdef IR_VISA_TEST_OVERRIDE
void setVisaRuntimePathForTest(const std::string &utf8Path)
{
    testVisaRuntimePath() = utf8::pathFromUtf8(utf8Path).wstring();
}
#endif
}
#else
namespace ir::transport {
std::unique_ptr<ScpiLink> openVisaLink(const std::string &, Deadline)
{
    throw api::Error(IR_UNSUPPORTED, "VISA transport requires Windows x64");
}
}
#endif

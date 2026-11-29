/* Windows-only unit test for the VISA SCPI link against a mock VISA runtime DLL.
 *
 * The test binary compiles station/instruments/visa_link.cpp with IR_VISA_TEST_OVERRIDE so the
 * runtime path comes from the test instead of System32. IR_station.dll keeps the production
 * LOAD_LIBRARY_SEARCH_SYSTEM32 lookup, so nothing here can weaken the shipped library.
 *
 * Covered: (a) async write/read through viWaitOnEvent timeout polling, (b) procedure cancellation
 * interrupting the 25 ms wait slice with IR_CANCELLED, (c) the viTerminate + viClose teardown of
 * pending async I/O, (d) the plain deadline path, (e) a missing runtime, (f) VI_SUCCESS_SYNC
 * completions that still deliver the completion event, (g) injected viTerminate/viClose failures
 * with the resulting buffer quarantine, and (h) that the shipped IR_station.dll never contains the
 * test-only runtime seam (production keeps the System32-only lookup).
 */
#include "api_common.h"
#include "asio_link.h"

#include <windows.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>

namespace {

int gFailures = 0;

void checkTrue(bool cond, const char *expr, int line)
{
    if (!cond) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        ++gFailures;
    }
}

#define CHECK(cond) checkTrue((cond), #cond, __LINE__)

/** Mirrors the counter order exported by sdk_tests/mock_visa_runtime.cpp. */
enum MockStat : uint32_t {
    StatApiVersion = 0,
    StatOpenDefaultRm,
    StatOpen,
    StatEnableEvent,
    StatSetAttribute,
    StatWriteAsync,
    StatReadAsync,
    StatWaitOnEvent,
    StatGetAttribute,
    StatTerminate,
    StatClose,
    StatCloseManager,
    StatCloseDevice,
    StatCloseEvent,
    StatPendingJobs,
    StatMaxWaitTimeout,
    StatCloseWithPendingJob,
    StatInvalidTerminate,
    StatStaleEventsDropped,
    MockStatCount
};

/** Mirrors the injected-fault flags exported by sdk_tests/mock_visa_runtime.cpp. */
enum MockFault : uint32_t {
    FaultFailTerminate = 1u << 0,
    FaultFailCloseDevice = 1u << 1,
    FaultSyncWrite = 1u << 2,
    FaultSyncWriteNullJob = 1u << 3,
    FaultLateEventAfterClose = 1u << 4
};

using MockStats = std::array<int32_t, static_cast<std::size_t>(MockStatCount)>;

class MockVisa {
public:
    explicit MockVisa(const std::filesystem::path &path)
    {
        module_ = LoadLibraryW(path.c_str());
        if (!module_) return;
        reset_ = function<void (*)(int32_t)>("ir_mock_visa_reset");
        getStats_ = function<int32_t (*)(int32_t *, uint32_t)>("ir_mock_visa_get_stats");
        copyLastWrite_ = function<int32_t (*)(char *, int32_t)>("ir_mock_visa_copy_last_write");
        setFaults_ = function<void (*)(uint32_t)>("ir_mock_visa_set_faults");
        setReply_ = function<void (*)(const char *, int32_t)>("ir_mock_visa_set_reply");
        setStall_ = function<void (*)(int32_t)>("ir_mock_visa_set_stall");
    }

    ~MockVisa()
    {
        if (module_) FreeLibrary(module_);
    }

    MockVisa(const MockVisa &) = delete;
    MockVisa &operator=(const MockVisa &) = delete;

    bool valid() const { return reset_ && getStats_ && copyLastWrite_ && setFaults_ && setReply_ && setStall_; }

    void reset(int32_t stallWaits) const { reset_(stallWaits); }

    void setFaults(uint32_t faults) const { setFaults_(faults); }

    void setStall(int32_t stallWaits) const { setStall_(stallWaits); }

    void setReply(const std::string &reply) const
    {
        setReply_(reply.data(), static_cast<int32_t>(reply.size()));
    }

    /** Counter snapshot; an export/field mismatch leaves it zeroed so the apiVersion gate trips. */
    MockStats stats() const
    {
        MockStats result{};
        if (getStats_(result.data(), static_cast<uint32_t>(result.size())) !=
            static_cast<int32_t>(result.size()))
            return MockStats{};
        return result;
    }

    int32_t waitCount() const noexcept { return stats()[StatWaitOnEvent]; }

    std::string lastWrite() const
    {
        char buffer[512]{};
        copyLastWrite_(buffer, static_cast<int32_t>(sizeof(buffer)));
        return buffer;
    }

private:
    template<class Pointer> Pointer function(const char *name) const
    {
        static_assert(std::is_pointer_v<Pointer>);
        return reinterpret_cast<Pointer>(GetProcAddress(module_, name));
    }

    HMODULE module_{};
    void (*reset_)(int32_t){};
    int32_t (*getStats_)(int32_t *, uint32_t){};
    int32_t (*copyLastWrite_)(char *, int32_t){};
    void (*setFaults_)(uint32_t){};
    void (*setReply_)(const char *, int32_t){};
    void (*setStall_)(int32_t){};
};

const MockVisa *gMock = nullptr;
int32_t gCancelAfterWaits = 0;

/** Procedure-style stop predicate: the hook recipe_runner installs for IR_RequestStop. */
bool cancelAfterWaitLoop(const void *) noexcept
{
    return gMock != nullptr && gMock->waitCount() >= gCancelAfterWaits;
}

ir::transport::Deadline after(std::chrono::milliseconds budget)
{
    return std::chrono::steady_clock::now() + budget;
}

std::string toUtf8(const std::filesystem::path &path)
{
    const auto text = path.u8string();
    return std::string(reinterpret_cast<const char *>(text.data()), text.size());
}

std::filesystem::path anchoredPath(const std::filesystem::path &path)
{
    std::error_code errorCode;
    const auto absolute = std::filesystem::absolute(path, errorCode);
    if (errorCode) return path.lexically_normal();
    const auto resolved = std::filesystem::weakly_canonical(absolute, errorCode);
    return errorCode ? absolute.lexically_normal() : resolved;
}

/** Mock runtime: argv[1] when given, else the DLL CMake places next to this executable. */
std::filesystem::path mockRuntimePath(int argc, char **argv)
{
    if (argc >= 2) return anchoredPath(std::filesystem::path(argv[1]));
    wchar_t module[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, module, static_cast<DWORD>(std::size(module)));
    if (length == 0 || length >= std::size(module)) return {};
    return anchoredPath(std::filesystem::path(module).parent_path() / L"ir_test_mock_visa.dll");
}

/** Runs one open/action cycle and reports the SDK status instead of throwing. */
std::string gLastError;

int32_t runLink(const std::function<void(ir::transport::ScpiLink &, ir::transport::Deadline)> &action,
                std::chrono::milliseconds budget,
                const std::string &resource = "USB0::MOCK::INSTR")
{
    gLastError.clear();
    try {
        const auto deadline = after(budget);
        auto link = ir::transport::openVisaLink(resource, deadline);
        action(*link, deadline);
        return IR_OK;
    } catch (const ir::api::Error &error) {
        gLastError = error.what();
        return error.code;
    }
}

constexpr const char *Command = "MEAS:CURR?\n";
constexpr const char *Reply = "IR,MOCK,1.0\n";

void testAsyncCompletion(const MockVisa &mock)
{
    // The first two viWaitOnEvent calls time out, so the host must keep polling in 25 ms slices.
    mock.reset(2);
    const auto status = runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
        link.writeAll(Command, deadline);
        CHECK(link.readDelimited('\n', deadline) == Reply);
    }, std::chrono::seconds(2));
    CHECK(status == IR_OK);
    CHECK(mock.lastWrite() == Command);

    const auto stats = mock.stats();
    CHECK(stats[StatWriteAsync] == 1 && stats[StatReadAsync] == 1);
    CHECK(stats[StatWaitOnEvent] >= 4);   // two polled timeouts plus one completion per transfer
    CHECK(stats[StatGetAttribute] == 4);  // status + count for the write and the read events
    CHECK(stats[StatCloseEvent] == 2);
    CHECK(stats[StatPendingJobs] == 0);
    CHECK(stats[StatCloseDevice] == 1 && stats[StatCloseManager] == 1);
    CHECK(stats[StatTerminate] == 0);
    CHECK(stats[StatInvalidTerminate] == 0);
    // Every viWaitOnEvent call must stay within the 25 ms cancellation slice.
    CHECK(stats[StatMaxWaitTimeout] <= 25);
}

void testCancellation(const MockVisa &mock)
{
    // The mock never completes, so only the cancellation predicate can end the wait loop.
    mock.reset(-1);
    gMock = &mock;
    gCancelAfterWaits = 3;
    int32_t status = IR_OK;
    std::chrono::milliseconds elapsed{};
    {
        const ir::transport::CancellationScope scope(nullptr, cancelAfterWaitLoop);
        const auto begin = std::chrono::steady_clock::now();
        status = runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
            link.readDelimited('\n', deadline);
        }, std::chrono::seconds(5));
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - begin);
    }
    gMock = nullptr;

    CHECK(status == IR_CANCELLED);
    // Generous wall-clock bound: the 5 s deadline must not be reached, while slow CI or an
    // antivirus scan between polls may stretch the three 25 ms slices.
    CHECK(elapsed < std::chrono::milliseconds(3000));
    const auto stats = mock.stats();
    CHECK(stats[StatWaitOnEvent] >= 3 && stats[StatWaitOnEvent] <= 40); // bounded polling
    CHECK(stats[StatTerminate] == 1);   // pending async I/O torn down before returning
    CHECK(stats[StatCloseDevice] == 1); // session closed while the caller's buffer was still live
    CHECK(stats[StatPendingJobs] == 0);
    CHECK(stats[StatCloseManager] == 1);
    CHECK(stats[StatMaxWaitTimeout] <= 25);
    CHECK(stats[StatInvalidTerminate] == 0);      // the exact job id was aborted
    CHECK(stats[StatCloseWithPendingJob] == 0);   // viTerminate ran before viClose(device)
}

void testDeadlineTimeout(const MockVisa &mock)
{
    mock.reset(-1);
    const auto begin = std::chrono::steady_clock::now();
    const auto status = runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline) {
        link.readDelimited('\n', after(std::chrono::milliseconds(150)));
    }, std::chrono::milliseconds(150));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - begin);

    CHECK(status == IR_TIMEOUT);
    CHECK(elapsed >= std::chrono::milliseconds(150));
    const auto stats = mock.stats();
    CHECK(stats[StatTerminate] == 1);
    CHECK(stats[StatCloseDevice] == 1 && stats[StatPendingJobs] == 0);
    CHECK(stats[StatInvalidTerminate] == 0);
    CHECK(stats[StatCloseWithPendingJob] == 0);
}

void testSyncCompletionStillDeliversEvent(const MockVisa &mock)
{
    // VI_SUCCESS_SYNC completes the write synchronously, but the runtime still queues the I/O
    // completion event, so the host must consume it exactly like an asynchronous completion
    // (VPP-4.3). Returning early here would leak the event into the next transfer.
    mock.reset(0);
    mock.setFaults(FaultSyncWrite);
    const auto status = runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
        link.writeAll(Command, deadline);
        CHECK(link.readDelimited('\n', deadline) == Reply);
    }, std::chrono::seconds(2));

    CHECK(status == IR_OK);
    CHECK(mock.lastWrite() == Command);
    const auto stats = mock.stats();
    CHECK(stats[StatWriteAsync] == 1 && stats[StatReadAsync] == 1);
    CHECK(stats[StatGetAttribute] == 4); // status + count for the write event and for the read event
    CHECK(stats[StatCloseEvent] == 2);
    CHECK(stats[StatPendingJobs] == 0);
    CHECK(stats[StatTerminate] == 0 && stats[StatInvalidTerminate] == 0);
}

void testSyncCompletionWithoutJobId(const MockVisa &mock)
{
    // Robustness injection, not a VPP-4.3 requirement: some runtimes may report a synchronous
    // completion with VI_NULL as the job id while still queuing the completion event. The event is
    // the contract here, so the transfer succeeds without ever calling viTerminate; this case is
    // recorded as defensive coverage rather than a vendor behaviour claim.
    mock.reset(0);
    mock.setFaults(FaultSyncWriteNullJob);
    const auto status = runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
        link.writeAll(Command, deadline);
        CHECK(link.readDelimited('\n', deadline) == Reply);
    }, std::chrono::seconds(2));

    CHECK(status == IR_OK);
    const auto stats = mock.stats();
    CHECK(stats[StatGetAttribute] == 4);
    CHECK(stats[StatCloseEvent] == 2);
    CHECK(stats[StatTerminate] == 0 && stats[StatInvalidTerminate] == 0);
}

void testTerminateFailureReliesOnSessionClose(const MockVisa &mock)
{
    // viTerminate fails but viClose(session) succeeds: closing the session aborts its pending I/O
    // (VPP-4.3), so the cancellation status is preserved and the link-owned buffers stay reusable.
    mock.reset(-1);
    mock.setFaults(FaultFailTerminate);
    gMock = &mock;
    gCancelAfterWaits = 3;
    int32_t status = IR_OK;
    {
        const ir::transport::CancellationScope scope(nullptr, cancelAfterWaitLoop);
        status = runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
            link.readDelimited('\n', deadline);
        }, std::chrono::seconds(5));
    }
    gMock = nullptr;

    CHECK(status == IR_CANCELLED);
    const auto stats = mock.stats();
    CHECK(stats[StatTerminate] == 1);
    CHECK(stats[StatCloseDevice] == 1);
    CHECK(stats[StatCloseWithPendingJob] == 1); // closed while the job was still pending
    CHECK(stats[StatPendingJobs] == 0);
    CHECK(stats[StatCloseManager] == 1);
    CHECK(stats[StatInvalidTerminate] == 0);
}

void testUnprovableTeardownQuarantines(const MockVisa &mock)
{
    // viTerminate and viClose both fail: nothing proves the pending read stopped referencing the
    // transfer buffer. The link must fail closed with a hard I/O error and keep the session, the
    // module and the buffers alive instead of releasing memory the runtime may still write to.
    mock.reset(-1);
    mock.setFaults(FaultFailTerminate | FaultFailCloseDevice);
    const auto status = runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
        link.readDelimited('\n', deadline);
    }, std::chrono::milliseconds(150), "USB0::MOCK::TEARDOWN");

    CHECK(status == IR_IO_ERROR);
    CHECK(gLastError.find("quarantined") != std::string::npos);
    const auto stats = mock.stats();
    CHECK(stats[StatTerminate] == 1);
    CHECK(stats[StatCloseDevice] == 1);
    CHECK(stats[StatCloseWithPendingJob] == 1);
    CHECK(stats[StatPendingJobs] == 1);  // nothing was torn down, so the job is still open
    CHECK(stats[StatCloseManager] == 0); // the quarantine keeps the manager session as well
    CHECK(stats[StatInvalidTerminate] == 0);
}

void testQuarantinedLinkRefusesFurtherUse(const MockVisa &mock)
{
    // After an unprovable teardown the link must reject every further operation instead of
    // reusing session state the runtime may still own.
    mock.reset(-1);
    mock.setFaults(FaultFailTerminate | FaultFailCloseDevice);
    auto link = ir::transport::openVisaLink("USB0::MOCK::LINKFAIL", after(std::chrono::milliseconds(150)));
    int32_t first = IR_OK;
    try {
        (void)link->readDelimited('\n', after(std::chrono::milliseconds(150)));
    } catch (const ir::api::Error &error) {
        first = error.code;
    }
    CHECK(first == IR_IO_ERROR);
    const int32_t writesAfterFailure = mock.stats()[StatWriteAsync];
    const int32_t readsAfterFailure = mock.stats()[StatReadAsync];

    // Every entry point on the same quarantined link fails closed without a new runtime call.
    int32_t second = IR_OK;
    std::string secondText;
    try {
        (void)link->readDelimited('\n', after(std::chrono::seconds(1)));
    } catch (const ir::api::Error &error) {
        second = error.code;
        secondText = error.what();
    }
    CHECK(second == IR_IO_ERROR);
    CHECK(secondText.find("quarantined") != std::string::npos);

    int32_t third = IR_OK;
    std::string thirdText;
    try {
        link->writeAll(Command, after(std::chrono::seconds(1)));
    } catch (const ir::api::Error &error) {
        third = error.code;
        thirdText = error.what();
    }
    CHECK(third == IR_IO_ERROR);
    CHECK(thirdText.find("quarantined") != std::string::npos);
    const auto stats = mock.stats();
    CHECK(stats[StatReadAsync] == readsAfterFailure);
    CHECK(stats[StatWriteAsync] == writesAfterFailure); // nothing reached the runtime again
}

void testQuarantinedResourceRefusesReopen(const MockVisa &mock)
{
    // An unprovable teardown isolates the physical VISA resource, not just the link object: a retry
    // loop (or a new device handle) must not be able to accumulate one leaked SessionState per
    // attempt. The resource key is the exact string passed to openVisaLink().
    const std::string resource = "USB0::MOCK::QUARANTINE";
    mock.reset(-1);
    mock.setFaults(FaultFailTerminate | FaultFailCloseDevice);
    const int32_t first = runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
        link.readDelimited('\n', deadline);
    }, std::chrono::milliseconds(150), resource);
    CHECK(first == IR_IO_ERROR);
    const int32_t opensAfterFailure = mock.stats()[StatOpen];

    int32_t reopen = IR_OK;
    std::string reopenText;
    try {
        (void)ir::transport::openVisaLink(resource, after(std::chrono::seconds(1)));
    } catch (const ir::api::Error &error) {
        reopen = error.code;
        reopenText = error.what();
    }
    CHECK(reopen == IR_IO_ERROR);
    CHECK(reopenText.find("quarantined") != std::string::npos);
    CHECK(mock.stats()[StatOpen] == opensAfterFailure);

    std::array<int32_t, 4> statuses{IR_OK, IR_OK, IR_OK, IR_OK};
    std::array<std::thread, 4> threads;
    for (std::size_t index = 0; index < threads.size(); ++index) {
        threads[index] = std::thread([&resource, &statuses, index] {
            try {
                (void)ir::transport::openVisaLink(resource, after(std::chrono::seconds(1)));
            } catch (const ir::api::Error &error) {
                statuses[index] = error.code;
            }
        });
    }
    for (auto &thread : threads) thread.join();
    for (const int32_t status : statuses) CHECK(status == IR_IO_ERROR);
    CHECK(mock.stats()[StatOpen] == opensAfterFailure);

    mock.reset(0);
    CHECK(runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
        link.writeAll(Command, deadline);
        CHECK(link.readDelimited('\n', deadline) == Reply);
    }, std::chrono::seconds(1), "USB0::MOCK::INDEPENDENT") == IR_OK);

    const auto roundTrip = [](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
        link.writeAll(Command, deadline);
        CHECK(link.readDelimited('\n', deadline) == Reply);
    };
    CHECK(runLink(roundTrip, std::chrono::seconds(1), "USB0::MOCK::REUSABLE") == IR_OK);
    CHECK(runLink(roundTrip, std::chrono::seconds(1), "USB0::MOCK::REUSABLE") == IR_OK);
}

void testQuarantineKeyIsCaseInsensitive(const MockVisa &mock)
{
    // The registry key mirrors the device endpoint key (lowercaseAscii of the resource), so a
    // differently cased spelling of the same physical resource cannot bypass the quarantine.
    mock.reset(-1);
    mock.setFaults(FaultFailTerminate | FaultFailCloseDevice);
    const int32_t first = runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
        link.readDelimited('\n', deadline);
    }, std::chrono::milliseconds(150), "USB0::MOCK::CaseKey");
    CHECK(first == IR_IO_ERROR);
    const int32_t opensAfterFailure = mock.stats()[StatOpen];

    for (const char *variant : {"USB0::MOCK::CASEKEY", "usb0::mock::casekey", "Usb0::Mock::CaseKey"}) {
        int32_t status = IR_OK;
        std::string text;
        try {
            (void)ir::transport::openVisaLink(variant, after(std::chrono::seconds(1)));
        } catch (const ir::api::Error &error) {
            status = error.code;
            text = error.what();
        }
        CHECK(status == IR_IO_ERROR);
        CHECK(text.find("quarantined") != std::string::npos);
    }
    CHECK(mock.stats()[StatOpen] == opensAfterFailure);
}

void testActiveResourceClaimIsExclusive(const MockVisa &mock)
{
    // While a resource is open in this process a second open fails as IR_BUSY; destroying the owner
    // releases the claim, so the same resource can be opened again afterwards.
    mock.reset(0);
    const std::string resource = "USB0::MOCK::EXCLUSIVE";
    auto owner = ir::transport::openVisaLink(resource, after(std::chrono::seconds(1)));

    for (int attempt = 0; attempt < 2; ++attempt) {
        int32_t status = IR_OK;
        try {
            (void)ir::transport::openVisaLink(resource, after(std::chrono::seconds(1)));
        } catch (const ir::api::Error &error) {
            status = error.code;
        }
        CHECK(status == IR_BUSY);
    }

    int32_t threaded = IR_OK;
    std::thread contender([&resource, &threaded] {
        try {
            (void)ir::transport::openVisaLink(resource, after(std::chrono::seconds(1)));
        } catch (const ir::api::Error &error) {
            threaded = error.code;
        }
    });
    contender.join();
    CHECK(threaded == IR_BUSY);

    owner.reset();
    CHECK(runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
        link.writeAll(Command, deadline);
        CHECK(link.readDelimited('\n', deadline) == Reply);
    }, std::chrono::seconds(1), resource) == IR_OK);
}

void testClosedSessionRefusesReuse(const MockVisa &mock)
{
    // A cancelled transfer that closes its session successfully leaves the link unusable: the closed
    // session must be rejected before any further runtime call instead of being reused.
    mock.reset(-1);
    mock.setFaults(0);
    auto link = ir::transport::openVisaLink("USB0::MOCK::INSTR", after(std::chrono::seconds(2)));
    gMock = &mock;
    gCancelAfterWaits = 3;
    int32_t cancelled = IR_OK;
    {
        const ir::transport::CancellationScope scope(nullptr, cancelAfterWaitLoop);
        try {
            (void)link->readDelimited('\n', after(std::chrono::seconds(5)));
        } catch (const ir::api::Error &error) {
            cancelled = error.code;
        }
    }
    gMock = nullptr;
    CHECK(cancelled == IR_CANCELLED);
    const int32_t readsAfterCancel = mock.stats()[StatReadAsync];

    int32_t reused = IR_OK;
    std::string reusedText;
    try {
        (void)link->readDelimited('\n', after(std::chrono::seconds(1)));
    } catch (const ir::api::Error &error) {
        reused = error.code;
        reusedText = error.what();
    }
    CHECK(reused == IR_IO_ERROR);
    CHECK(reusedText.find("session is closed") != std::string::npos);
    CHECK(mock.stats()[StatReadAsync] == readsAfterCancel);
}

void testStaleEventNotDeliveredToNextTransfer(const MockVisa &mock)
{
    // A closed session may leave a late completion event behind. It must never contribute its
    // status/count to the next transfer: the runtime filters events by session and the SDK opens a
    // fresh session for every link.
    mock.reset(-1);
    mock.setFaults(FaultFailTerminate | FaultLateEventAfterClose);
    gMock = &mock;
    gCancelAfterWaits = 3;
    int32_t cancelled = IR_OK;
    {
        const ir::transport::CancellationScope scope(nullptr, cancelAfterWaitLoop);
        cancelled = runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
            link.readDelimited('\n', deadline);
        }, std::chrono::seconds(5));
    }
    gMock = nullptr;

    CHECK(cancelled == IR_CANCELLED);
    CHECK(mock.stats()[StatStaleEventsDropped] == 0);

    const int32_t terminatesBefore = mock.stats()[StatTerminate];
    mock.setFaults(0);
    mock.setStall(0);
    const auto status = runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
        CHECK(link.readDelimited('\n', deadline) == Reply);
    }, std::chrono::seconds(2));
    CHECK(status == IR_OK);
    const auto stats = mock.stats();
    CHECK(stats[StatStaleEventsDropped] == 1); // the late event existed and was never consumed
    CHECK(stats[StatGetAttribute] == 2);       // exactly one completion: this transfer's own
    CHECK(stats[StatTerminate] == terminatesBefore); // the success path never aborts a job
}

void testShortTransfer(const MockVisa &mock)
{
    // Short commands and one-character replies must round-trip exactly through the synchronous
    // write path, and a reply without the delimiter is still accepted (USB INSTR end-of-message).
    mock.reset(0);
    mock.setFaults(FaultSyncWrite);
    mock.setReply("K\n");
    const auto status = runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
        link.writeAll("*IDN?\n", deadline);
        CHECK(link.readDelimited('\n', deadline) == "K\n");
    }, std::chrono::seconds(1));
    CHECK(status == IR_OK);
    CHECK(mock.lastWrite() == "*IDN?\n");
    auto stats = mock.stats();
    CHECK(stats[StatGetAttribute] == 4);
    CHECK(stats[StatCloseEvent] == 2);
    CHECK(stats[StatPendingJobs] == 0);

    mock.reset(0);
    mock.setReply("K");
    const auto noDelimiter = runLink([](ir::transport::ScpiLink &link, ir::transport::Deadline deadline) {
        CHECK(link.readDelimited('\n', deadline) == "K");
    }, std::chrono::seconds(1));
    CHECK(noDelimiter == IR_OK);
}

void testMissingRuntime()
{
    ir::transport::setVisaRuntimePathForTest("");
    int32_t status = IR_OK;
    try {
        ir::transport::openVisaLink("USB0::MOCK::INSTR", after(std::chrono::seconds(1)));
    } catch (const ir::api::Error &error) {
        status = error.code;
    }
    CHECK(status == IR_UNSUPPORTED);
}

std::string readBinary(const std::filesystem::path &path)
{
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

bool containsBytes(const std::string &haystack, std::string_view needle)
{
    return !needle.empty() && haystack.find(needle) != std::string::npos;
}

std::string utf16le(const wchar_t *text)
{
    std::string bytes;
    for (const wchar_t *cursor = text; *cursor != 0; ++cursor) {
        const auto unit = static_cast<uint32_t>(*cursor);
        bytes.push_back(static_cast<char>(unit & 0xff));
        bytes.push_back(static_cast<char>((unit >> 8) & 0xff));
    }
    return bytes;
}

/** The seam is compile-time only; this proves the shipped library never carries it. */
void testShippedLibraryHasNoTestSeam(const std::filesystem::path &stationDll)
{
    wchar_t self[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
    CHECK(length > 0 && length < std::size(self));
    // Positive control: this executable is compiled with IR_VISA_TEST_OVERRIDE.
    CHECK(containsBytes(readBinary(self), "IR_VISA_TEST_OVERRIDE:test-seam"));

    const auto stationBytes = readBinary(stationDll);
    CHECK(!stationBytes.empty());
    CHECK(!containsBytes(stationBytes, "IR_VISA_TEST_OVERRIDE"));
    // Production keeps the System32-only lookup, so the wide literal must still be in the DLL.
    CHECK(containsBytes(stationBytes, utf16le(L"visa64.dll")));
}
}

int main(int argc, char **argv)
{
    const auto mockPath = mockRuntimePath(argc, argv);
    const auto mockUtf8 = toUtf8(mockPath);
    MockVisa mock(mockPath);
    if (!mock.valid()) {
        std::fprintf(stderr, "cannot load mock VISA runtime from %s (Win32 error %lu)\n",
                     mockUtf8.c_str(), GetLastError());
        return 2;
    }
    ir::transport::setVisaRuntimePathForTest(mockUtf8);
    // The counter export only answers with a matching field count, so this also guards the layout.
    if (mock.stats()[StatApiVersion] != 1) {
        std::fprintf(stderr, "mock VISA statistics layout mismatch (expected apiVersion 1)\n");
        return 2;
    }

    try {
    testAsyncCompletion(mock);
    testCancellation(mock);
    testDeadlineTimeout(mock);
    testSyncCompletionStillDeliversEvent(mock);
    testSyncCompletionWithoutJobId(mock);
    testTerminateFailureReliesOnSessionClose(mock);
    testUnprovableTeardownQuarantines(mock);
    testQuarantinedResourceRefusesReopen(mock);
    testQuarantineKeyIsCaseInsensitive(mock);
    testActiveResourceClaimIsExclusive(mock);
    testQuarantinedLinkRefusesFurtherUse(mock);
    testClosedSessionRefusesReuse(mock);
    testStaleEventNotDeliveredToNextTransfer(mock);
    testShortTransfer(mock);
    testMissingRuntime();
    // Second argument: the shipped IR_station.dll that must not contain the test-only seam.
    if (argc < 3) {
        std::fprintf(stderr, "usage: visa_link_test <mock-visa.dll> <IR_station.dll>\n");
        return 2;
    }
    testShippedLibraryHasNoTestSeam(anchoredPath(std::filesystem::path(argv[2])));
    } catch (const ir::api::Error &error) {
        std::fprintf(stderr, "FAIL: unexpected SDK error escaped a VISA test: %s (code %d)\n",
                     error.what(), error.code);
        return 1;
    } catch (...) {
        std::fprintf(stderr, "FAIL: unexpected exception escaped a VISA test\n");
        return 1;
    }

    if (gFailures != 0) {
        std::fprintf(stderr, "%d VISA link check(s) failed\n", gFailures);
        return 1;
    }
    std::printf("visa link checks passed\n");
    return 0;
}

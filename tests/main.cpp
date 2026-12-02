#include <cstdlib>
#include "test_framework.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#if defined(_WIN32)
#include <io.h>
#include <process.h>
#include <windows.h>
#define AETHER_TEST_WRITE(text, len) _write(2, text, static_cast<unsigned>(len))
#else
#include <unistd.h>
#define AETHER_TEST_WRITE(text, len) (void)!write(2, text, len)
#endif

namespace {

unsigned long ProcessId() {
#if defined(_WIN32)
    return static_cast<unsigned long>(_getpid());
#else
    return static_cast<unsigned long>(getpid());
#endif
}

// Integer to text by hand: a crash handler cannot rely on printf.
void WriteNumber(int value) {
    char digits[12];
    int count = 0;
    if (value <= 0) {
        digits[count++] = '0';
    } else {
        char reversed[12];
        int written = 0;
        while (value > 0 && written < 12) {
            reversed[written++] = static_cast<char>('0' + value % 10);
            value /= 10;
        }
        while (written > 0) digits[count++] = reversed[--written];
    }
    AETHER_TEST_WRITE(digits, static_cast<unsigned>(count));
}

// Writes where the run died. Only async-signal-safe work belongs here: raw writes, no allocation, no printf.
void WriteCrashLocation(const char* kind) {
    AETHER_TEST_WRITE("\n*** ", 5);
    AETHER_TEST_WRITE(kind, std::strlen(kind));
    const char* testLabel = " in test: ";
    AETHER_TEST_WRITE(testLabel, std::strlen(testLabel));
    if (const char* name = aether::test::CurrentTest()) {
        AETHER_TEST_WRITE(name, std::strlen(name));
    } else {
        AETHER_TEST_WRITE("(outside any test)", 18);
    }
    // The check matters more than the test: a test can be a hundred checks long, and naming only the test
    // still leaves the failing line to be found by hand.
    const auto& check = aether::test::CurrentCheck();
    if (check.expression) {
        const char* checkLabel = "\n***   last check: ";
        AETHER_TEST_WRITE(checkLabel, std::strlen(checkLabel));
        AETHER_TEST_WRITE(check.expression, std::strlen(check.expression));
        if (check.file) {
            const char* open = " (";
            AETHER_TEST_WRITE(open, std::strlen(open));
            AETHER_TEST_WRITE(check.file, std::strlen(check.file));
            AETHER_TEST_WRITE(":", 1);
            WriteNumber(check.line);
            AETHER_TEST_WRITE(")", 1);
        }
    }
    AETHER_TEST_WRITE("\n", 1);
}

// Names the test and the check that crashed. A fatal signal otherwise ends the run with output still
// buffered and no clue where it happened, which is how a release was blocked by "Illegal instruction".
extern "C" void OnFatalSignal(int signal) {
    WriteCrashLocation("fatal signal");
    std::signal(signal, SIG_DFL);
    std::raise(signal);
}

#if defined(_WIN32)
// Structured exceptions never reach std::signal on Windows: an assertion raises a breakpoint and a null
// dereference raises an access violation, so the handler above prints nothing there. This is that path,
// and it is the one CI needs -- the release-blocking trap was a Windows-style assertion abort.
LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* info) {
    const char* kind = "fatal exception";
    if (info != nullptr && info->ExceptionRecord != nullptr) {
        switch (info->ExceptionRecord->ExceptionCode) {
            case EXCEPTION_BREAKPOINT: kind = "assertion trap"; break;
            case EXCEPTION_ACCESS_VIOLATION: kind = "access violation"; break;
            case EXCEPTION_ILLEGAL_INSTRUCTION: kind = "illegal instruction"; break;
            case EXCEPTION_INT_DIVIDE_BY_ZERO: kind = "integer divide by zero"; break;
            case EXCEPTION_STACK_OVERFLOW: kind = "stack overflow"; break;
            default: break;
        }
    }
    WriteCrashLocation(kind);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

// Every test that writes scratch state asks the system for a temp directory and uses a fixed name inside
// it, so a file left behind by a failed run can fail the next one before its logic executes. Give each run
// a private directory and point the temp environment at it: one place instead of 150 test-side helpers.
// A PID is only a diagnostic label: two containers can share a scratch root with unrelated PID
// namespaces. Claim a fresh leaf atomically and never scan or remove directories owned by other runs.
// A killed run can leave its leaf behind; remove such remnants only after all users of the root have stopped.
std::filesystem::path ClaimRunDirectory(const std::filesystem::path& root, std::error_code& error) {
    const auto absoluteRoot = std::filesystem::absolute(root, error);
    if (error) return {};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto prefix = "aether-tests-" + std::to_string(ProcessId()) + "-" + std::to_string(stamp) + "-";
    for (int attempt = 0; attempt < 128; ++attempt) {
        const auto leaf = absoluteRoot / (prefix + std::to_string(attempt));
        if (std::filesystem::create_directory(leaf, error)) return leaf;
        // An existing directory can return false without an error; other existing entry types can set file_exists.
        if (error && error != std::errc::file_exists) return {};
    }
    error = std::make_error_code(std::errc::file_exists);
    return {};
}

std::filesystem::path PrepareRunDirectory() {
    std::error_code error;
    // Honour the configured scratch drive for direct calls as well as the temp environment set by CTest.
    if (const char* configured = std::getenv("AETHER_TEST_TEMP_DIR"); configured != nullptr && *configured != '\0') {
        const std::filesystem::path root(configured);
        std::filesystem::create_directories(root, error);
        if (!error) {
            const auto leaf = ClaimRunDirectory(root, error);
            if (!leaf.empty()) return leaf;
        }
        std::fprintf(stderr, "AETHER_TEST_TEMP_DIR=%s could not be used (%s); falling back to the system temp\n",
                     configured, error.message().c_str());
    }
    auto root = std::filesystem::temp_directory_path(error);
    if (error) root = std::filesystem::current_path(error);
    if (!error) {
        const auto leaf = ClaimRunDirectory(root, error);
        if (!leaf.empty()) return leaf;
    }
    std::fprintf(stderr, "Could not create a private test scratch directory under %s (%s); tests were not run\n",
                 root.string().c_str(), error.message().c_str());
    return {};
}

bool PointTempEnvironmentAt(const std::filesystem::path& dir) {
#if defined(_WIN32)
    return _wputenv_s(L"TEMP", dir.c_str()) == 0 && _wputenv_s(L"TMP", dir.c_str()) == 0;
#else
    return setenv("TMPDIR", dir.c_str(), 1) == 0 && setenv("TMP", dir.c_str(), 1) == 0 && setenv("TEMP", dir.c_str(), 1) == 0;
#endif
}

void RemoveRunDirectory(const std::filesystem::path& dir) {
    if (dir.empty()) return;
    std::error_code error;
    std::filesystem::remove_all(dir, error);
    if (error) {
        std::fprintf(stderr, "\nscratch state left in %s (%s)\n", dir.string().c_str(), error.message().c_str());
    }
}

} // namespace

int main() {
    // Line by line, so a crash loses nothing already printed.
#if defined(_WIN32)
    std::setvbuf(stdout, nullptr, _IONBF, 0); // MSVC has no line buffering
#else
    std::setvbuf(stdout, nullptr, _IOLBF, BUFSIZ);
#endif
    for (int s : {SIGSEGV, SIGABRT, SIGFPE, SIGILL}) std::signal(s, OnFatalSignal);
#if defined(SIGBUS)
    std::signal(SIGBUS, OnFatalSignal);
#endif
#if defined(_WIN32)
    SetUnhandledExceptionFilter(OnUnhandledException);
#endif
    // Before any test runs, so every test's scratch state is private to this run.
    const std::filesystem::path runDirectory = PrepareRunDirectory();
    if (runDirectory.empty()) return 1;
    if (!PointTempEnvironmentAt(runDirectory)) {
        std::fprintf(stderr, "Could not set the private test scratch environment; tests were not run\n");
        RemoveRunDirectory(runDirectory);
        return 1;
    }
    const int failures = aether::test::RunAll();
    RemoveRunDirectory(runDirectory);
    return failures;
}

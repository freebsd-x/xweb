// libFuzzer harness for xweb's JavaScript engine (review #6): parser,
// bytecode VM and baseline JIT. Each input is a script, run in a fresh
// Runtime with a step budget (so an endless loop stops), then its promise
// jobs. The JIT compiles eagerly (XWEB_JIT_EAGER) so it sees every function,
// not only hot ones; FBX_FUZZ_NO_JIT=1 fuzzes the VM alone.
//
// Build: meson setup build-fuzz -Dfuzz=true; ninja -C build-fuzz xjs_fuzz
// Run (memory-capped, as every xweb run must be):
//   build-fuzz/xjs_fuzz -dict=sdk/xweb/fuzz/js.dict -rss_limit_mb=2048 \
//       -malloc_limit_mb=1024 -timeout=10 CORPUS sdk/xweb/fuzz/seeds

#include "xweb/js.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string_view>

extern "C" int LLVMFuzzerInitialize(int*, char***) {
    // Read once by jit.cc, on first use: set before any Runtime exists.
    const char* no = std::getenv("FBX_FUZZ_NO_JIT");
    if (no && std::strcmp(no, "1") == 0) setenv("XWEB_NO_JIT", "1", 1);
    else setenv("XWEB_JIT_EAGER", "1", 0);
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    using namespace fbx::xweb::js;
    Runtime rt;
    rt.setConsole([](std::string_view, const std::string&) {});
    rt.setErrorReporter([](const std::string&) {});
    rt.setStepBudget(300'000);
    (void)rt.evaluate(std::string_view(reinterpret_cast<const char*>(data), size), "fuzz", false);
    // Promise jobs, each a new task with the whole budget; bounded, since a
    // job may queue another forever.
    // A job that runs out of budget throws Terminated out of runJobs (the
    // browser's task wrapper catches it the same way, script_impl.h).
    for (int i = 0; i < 8 && rt.hasPendingJobs(); i++) {
        rt.resetSteps();
        try {
            rt.runJobs();
        } catch (const Terminated&) {
        }
    }
    return 0;
}

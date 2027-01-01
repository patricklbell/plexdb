#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_message.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>

#include <exception>
#include <stacktrace>
#include <sstream>
#include <string>

import plexdb.base;

namespace {

    [[maybe_unused]]
    static std::string filter_stacktrace(const std::stacktrace& st) {
        std::ostringstream oss;

        for (std::size_t i = 0; i < st.size(); ++i) {
            auto frame = st[i];

            std::string file = frame.source_file();
            int         line = frame.source_line();
            std::string desc = frame.description(); // may be empty

            // Filter out internal frames based on file path or description
            bool is_shortened = false;
            if (
                // file.find("catch2") != std::string::npos ||
                file.find("/bits/") != std::string::npos || file.find("/include/c++/") != std::string::npos
            ) {
                is_shortened = true;
            }

            if (
                // desc.find("CATCH2_INTERNAL") != std::string::npos ||
                desc.find("assert_true") != std::string::npos
            ) {
                is_shortened = true;
            }

            oss << "#" << i;
            if (is_shortened) {
                oss << " [filtered]";
            } else {
                oss << " " << (desc.empty() ? "[unknown]" : desc);
            }
            oss << " at " << (file.empty() ? "??" : file) << ":" << line << "\n";
        }

        return oss.str();
    }

    // @note FAIL rather than FAIL_CHECK: execution must not continue past a broken invariant.
    // With exceptions enabled it aborts only the current test case (coroutine promises carry the
    // exception to the awaiter); without them Catch2 terminates the process.
    // @note ignored once the test has failed: unwinding destroys job sets that are still running
    void catch2_assert_handler(const char* msg, const char* file_name, const char* function_name, unsigned line_number) {
        if (std::uncaught_exceptions() > 0) {
            return;
        }
        FAIL(
            "Assert failed \"" << msg << "\" at " << function_name << " in " << file_name << ":" << line_number
        );
    }

    struct AssertHandlerInstaller {
        AssertHandlerInstaller() {
            plexdb::set_assert_handler(&catch2_assert_handler);
        }
    };
    static AssertHandlerInstaller g_assert_install;

}

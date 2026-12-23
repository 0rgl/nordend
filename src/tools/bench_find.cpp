// Finding files benchmark (ROADMAP 8b). Not installed.
//
//   nordend-bench-find [--hidden] [--runs N] [--results] DIR QUERY...
//
// Per run and query, as Ctrl+F does it: FileFinder starts listing DIR on the worker pool and the
// query is set at once (typed as the palette opens). Prints the time to the first results, to the
// end of the listing, and how many entries; then the time to match the whole list again with each
// query (a new query typed once the listing is done). Run 1 after dropping the caches is the cold
// number (`echo 3 | sudo tee /proc/sys/vm/drop_caches` before it). --results times the results as
// a folder (Ctrl+Enter) instead: until the first files and until all are in.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/memory.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_model.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/search.hpp"
#include "nordend/views/file_finder.hpp"

namespace {

namespace core = nordend::core;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

double ms_since(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

}  // namespace

int main(int argc, char** argv) {
    try {
        core::give_back_large_blocks();
        bool hidden = false;
        bool results = false;
        int runs = 3;
        std::vector<std::string> args;
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg = argv[i];
            if (arg == "--hidden") {
                hidden = true;
            } else if (arg == "--results") {
                results = true;
            } else if (arg == "--runs" && i + 1 < argc) {
                runs = std::atoi(argv[++i]);
            } else {
                args.emplace_back(arg);
            }
        }
        if (args.size() < 2) {
            std::fputs("usage: nordend-bench-find [--hidden] [--runs N] [--results] DIR QUERY...\n",
                       stderr);
            return 2;
        }
        const std::filesystem::path root = args[0];
        const std::vector<std::string> queries(args.begin() + 1, args.end());

        core::EventLoop loop;
        core::WorkerPool pool{loop};
        const auto anonymous_mb = [] {
            return static_cast<double>(core::read_memory_report().anonymous) / 1e6;
        };
        std::printf("anonymous memory at start: %.1f MB\n", anonymous_mb());
        std::printf("%u workers\n", static_cast<unsigned>(pool.thread_count()));
        if (results) {
            nordend::fs::DirectoryWatcher watcher{loop};
            const auto mime = nordend::fs::MimeDatabase::load();
            for (int run = 1; run <= runs; ++run) {
                for (const std::string& query : queries) {
                    nordend::fs::DirectoryModel model{loop, pool, watcher, mime};
                    double first = -1.0;
                    const Clock::time_point start = Clock::now();
                    model.set_change_handler([&](const auto& /*change*/) {
                        if (first < 0.0 && !model.listing().entries().empty()) {
                            first = ms_since(start);
                        }
                        if (!model.loading()) {
                            loop.quit(0);
                        }
                    });
                    model.set_filter(hidden, {});
                    model.open(nordend::fs::search_path(root, query));
                    loop.run();
                    std::printf("run %d  %-12s first %8.2f ms  all %8.2f ms  %6zu files%s\n", run,
                                query.c_str(), first, ms_since(start),
                                model.listing().entries().size(),
                                model.problem().empty() ? "" : " (stopped)");
                }
            }
            return 0;
        }
        for (int run = 1; run <= runs; ++run) {
            for (const std::string& query : queries) {
                double first = -1.0;
                double done = -1.0;
                bool listening = true;  // the first phase: the handler ends the loop
                const Clock::time_point start = Clock::now();
                nordend::views::FileFinder finder{
                    pool, [&] {
                        if (first < 0.0 && !finder.results().empty()) {
                            first = ms_since(start);
                        }
                        if (listening && !finder.scanning() && !finder.matching()) {
                            listening = false;
                            done = ms_since(start);
                            loop.quit(0);
                        }
                    }};
                finder.start(root, hidden);
                finder.set_query(query);
                const auto watchdog = loop.add_timer(120s, 0ms, [&loop] { loop.quit(1); });
                loop.run();
                loop.remove(watchdog);
                const std::string best =
                    finder.results().empty() ? std::string{"-"} : finder.results().front().path;

                // The same query again over the whole list, as when typed after the listing.
                finder.set_query({});
                const Clock::time_point again = Clock::now();
                double rematch = -1.0;
                finder.set_query(query);
                if (finder.matching()) {
                    // Answers come through the changed handler above: wait for the last.
                    const auto poll = loop.add_timer(1ms, 1ms, [&] {
                        if (!finder.matching()) {
                            rematch = ms_since(again);
                            loop.quit(0);
                        }
                    });
                    loop.run();
                    loop.remove(poll);
                }
                std::printf(
                    "run %d  %-12s first %8.2f ms  listed %9.2f ms  %8zu entries%s  "
                    "match all %7.2f ms  paths %5.1f MB  best: %s\n",
                    run, query.c_str(), first, done, finder.entries(),
                    finder.walked().truncated ? " (stopped)" : "", rematch,
                    static_cast<double>(finder.bytes()) / 1e6, best.c_str());
                std::printf("  anonymous memory with the paths: %.1f MB\n", anonymous_mb());
            }
            core::give_back_free_memory();
            std::printf("  anonymous memory once let go: %.1f MB\n", anonymous_mb());
        }
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "nordend-bench-find: %s\n", e.what());
        return 1;
    }
}

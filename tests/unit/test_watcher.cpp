#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include "syncbox/watcher/file_watcher.hpp"

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using syncbox::watcher::EventKind;
using syncbox::watcher::FileEvent;
using syncbox::watcher::FileWatcher;
using syncbox::watcher::WatchError;
using syncbox::watcher::make_file_watcher;

/// How long a test waits for an expected event before giving up. Generous:
/// a loaded CI machine is slow, and a false failure here is worse than a
/// slow pass.
constexpr auto kTimeout = 10s;

/// Collects events from a watcher thread and lets a test wait for a
/// predicate, rather than sleeping and hoping.
class EventCollector {
  public:
    void operator()(const FileEvent& event) {
        {
            const std::lock_guard lock{mutex_};
            events_.push_back(event);
        }
        changed_.notify_all();
    }

    /// Waits until @p predicate is satisfied by the events seen so far.
    template <typename Predicate>
    [[nodiscard]] bool wait_for(Predicate predicate,
                                std::chrono::milliseconds timeout = kTimeout) {
        std::unique_lock lock{mutex_};
        return changed_.wait_for(lock, timeout,
                                 [&] { return predicate(events_); });
    }

    /// Waits for an event of @p kind naming @p display.
    [[nodiscard]] bool wait_for_event(EventKind kind, std::string_view display,
                                      std::chrono::milliseconds timeout = kTimeout) {
        return wait_for(
            [kind, display](const std::vector<FileEvent>& events) {
                return std::any_of(events.begin(), events.end(),
                                   [kind, display](const FileEvent& e) {
                                       return e.kind == kind && e.path.has_value() &&
                                              e.path->display() == display;
                                   });
            },
            timeout);
    }

    [[nodiscard]] std::size_t count() {
        const std::lock_guard lock{mutex_};
        return events_.size();
    }

    [[nodiscard]] std::vector<FileEvent> snapshot() {
        const std::lock_guard lock{mutex_};
        return events_;
    }

    void clear() {
        const std::lock_guard lock{mutex_};
        events_.clear();
    }

  private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<FileEvent> events_;
};

class TempDir {
  public:
    TempDir() {
        static std::atomic<int> counter{0};
        root_ = fs::temp_directory_path() /
                ("syncbox_watch_" + std::to_string(counter.fetch_add(1)) + "_" +
                 std::to_string(reinterpret_cast<std::uintptr_t>(this)));
        fs::create_directories(root_);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    [[nodiscard]] const fs::path& root() const { return root_; }

    void write(std::string_view relative, std::string_view content) {
        const fs::path p = root_ / relative;
        fs::create_directories(p.parent_path());
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

  private:
    fs::path root_;
};

// --- construction and lifecycle -------------------------------------------

TEST(FileWatcher, IsSupportedOnThisPlatform) {
#if defined(_WIN32)
    EXPECT_TRUE(syncbox::watcher::file_watcher_supported());
#else
    GTEST_SKIP() << "no backend on this platform yet";
#endif
}

TEST(FileWatcher, StartsAndStops) {
    TempDir tmp;
    auto watcher = make_file_watcher(tmp.root());
    ASSERT_TRUE(watcher.has_value());
    EXPECT_FALSE((*watcher)->running());

    EventCollector collector;
    const auto started = (*watcher)->start(std::ref(collector));
    ASSERT_TRUE(started.has_value())
        << syncbox::watcher::describe(started.error());
    EXPECT_TRUE((*watcher)->running());

    (*watcher)->stop();
    EXPECT_FALSE((*watcher)->running());
}

TEST(FileWatcher, StopIsIdempotent) {
    TempDir tmp;
    auto watcher = make_file_watcher(tmp.root());
    ASSERT_TRUE(watcher.has_value());
    EventCollector collector;
    ASSERT_TRUE((*watcher)->start(std::ref(collector)).has_value());

    (*watcher)->stop();
    (*watcher)->stop();  // must not hang, crash, or throw
    (*watcher)->stop();
    EXPECT_FALSE((*watcher)->running());
}

TEST(FileWatcher, StoppingWithoutStartingIsSafe) {
    TempDir tmp;
    auto watcher = make_file_watcher(tmp.root());
    ASSERT_TRUE(watcher.has_value());
    (*watcher)->stop();
    EXPECT_FALSE((*watcher)->running());
}

TEST(FileWatcher, DoubleStartIsRejected) {
    TempDir tmp;
    auto watcher = make_file_watcher(tmp.root());
    ASSERT_TRUE(watcher.has_value());
    EventCollector collector;
    ASSERT_TRUE((*watcher)->start(std::ref(collector)).has_value());

    const auto second = (*watcher)->start(std::ref(collector));
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error(), WatchError::AlreadyRunning);
    (*watcher)->stop();
}

TEST(FileWatcher, DestructorStopsCleanly) {
    TempDir tmp;
    EventCollector collector;
    {
        auto watcher = make_file_watcher(tmp.root());
        ASSERT_TRUE(watcher.has_value());
        ASSERT_TRUE((*watcher)->start(std::ref(collector)).has_value());
        tmp.write("a.txt", "x");
    }  // no hang, no callback after destruction
    SUCCEED();
}

TEST(FileWatcher, ReportsRootPath) {
    TempDir tmp;
    auto watcher = make_file_watcher(tmp.root());
    ASSERT_TRUE(watcher.has_value());
    EXPECT_EQ((*watcher)->root(), tmp.root());
}

// --- start failures --------------------------------------------------------

TEST(FileWatcher, MissingRootIsRejected) {
    auto watcher = make_file_watcher("D:/definitely/not/real/xyzzy");
    ASSERT_TRUE(watcher.has_value());
    EventCollector collector;
    const auto started = (*watcher)->start(std::ref(collector));
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), WatchError::RootMissing);
    EXPECT_FALSE((*watcher)->running());
}

TEST(FileWatcher, RootThatIsAFileIsRejected) {
    TempDir tmp;
    tmp.write("a.txt", "x");
    auto watcher = make_file_watcher(tmp.root() / "a.txt");
    ASSERT_TRUE(watcher.has_value());
    EventCollector collector;
    const auto started = (*watcher)->start(std::ref(collector));
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), WatchError::RootNotDirectory);
}

TEST(FileWatcher, EveryErrorHasADescription) {
    for (const auto e : {WatchError::RootMissing, WatchError::RootNotDirectory,
                         WatchError::AccessDenied, WatchError::AlreadyRunning,
                         WatchError::PlatformFailure, WatchError::Unsupported}) {
        EXPECT_FALSE(syncbox::watcher::describe(e).empty());
        EXPECT_NE(syncbox::watcher::describe(e), "unknown watch error");
    }
}

// --- event delivery --------------------------------------------------------
#if defined(_WIN32)

/// Fixture for tests that make real filesystem changes.
class WatcherEvents : public ::testing::Test {
  protected:
    void SetUp() override {
        auto created = make_file_watcher(tmp_.root());
        ASSERT_TRUE(created.has_value());
        watcher_ = std::move(*created);
        const auto started = watcher_->start(std::ref(collector_));
        ASSERT_TRUE(started.has_value())
            << syncbox::watcher::describe(started.error());
        // No sleep here on purpose: start() guarantees the first read is
        // issued before it returns, so changes made now cannot be missed.
    }

    void TearDown() override {
        if (watcher_) {
            watcher_->stop();
        }
    }

    TempDir tmp_;
    EventCollector collector_;
    std::unique_ptr<FileWatcher> watcher_;
};

TEST_F(WatcherEvents, ReportsFileCreation) {
    tmp_.write("created.txt", "hello");
    EXPECT_TRUE(collector_.wait_for_event(EventKind::Created, "created.txt"));
}

TEST_F(WatcherEvents, ReportsFileModification) {
    tmp_.write("mod.txt", "first");
    ASSERT_TRUE(collector_.wait_for_event(EventKind::Created, "mod.txt"));
    collector_.clear();

    tmp_.write("mod.txt", "second and longer");
    EXPECT_TRUE(collector_.wait_for_event(EventKind::Modified, "mod.txt"));
}

TEST_F(WatcherEvents, ReportsFileDeletion) {
    tmp_.write("doomed.txt", "x");
    ASSERT_TRUE(collector_.wait_for_event(EventKind::Created, "doomed.txt"));
    collector_.clear();

    fs::remove(tmp_.root() / "doomed.txt");
    EXPECT_TRUE(collector_.wait_for_event(EventKind::Deleted, "doomed.txt"));
}

TEST_F(WatcherEvents, ReportsRenameWithBothPaths) {
    tmp_.write("before.txt", "x");
    ASSERT_TRUE(collector_.wait_for_event(EventKind::Created, "before.txt"));
    collector_.clear();

    fs::rename(tmp_.root() / "before.txt", tmp_.root() / "after.txt");

    ASSERT_TRUE(collector_.wait_for([](const std::vector<FileEvent>& events) {
        return std::any_of(events.begin(), events.end(), [](const FileEvent& e) {
            return e.kind == EventKind::Renamed;
        });
    })) << "no rename event arrived";

    const auto events = collector_.snapshot();
    const auto it = std::find_if(events.begin(), events.end(), [](const FileEvent& e) {
        return e.kind == EventKind::Renamed;
    });
    ASSERT_NE(it, events.end());
    // The contract: a Renamed always carries both halves.
    ASSERT_TRUE(it->old_path.has_value());
    ASSERT_TRUE(it->path.has_value());
    EXPECT_EQ(it->old_path->display(), "before.txt");
    EXPECT_EQ(it->path->display(), "after.txt");
}

TEST_F(WatcherEvents, WatchesSubdirectoriesRecursively) {
    tmp_.write("nested/deep/file.txt", "x");
    EXPECT_TRUE(collector_.wait_for([](const std::vector<FileEvent>& events) {
        return std::any_of(events.begin(), events.end(), [](const FileEvent& e) {
            return e.path.has_value() &&
                   e.path->display().find("nested/deep/file.txt") != std::string::npos;
        });
    })) << "no event for a file three levels down";
}

TEST_F(WatcherEvents, PathsUseForwardSlashes) {
    tmp_.write("sub/dir/f.txt", "x");
    ASSERT_TRUE(collector_.wait_for([](const std::vector<FileEvent>& events) {
        return std::any_of(events.begin(), events.end(), [](const FileEvent& e) {
            return e.path.has_value() && e.path->display().find('/') != std::string::npos;
        });
    }));
    for (const auto& e : collector_.snapshot()) {
        if (e.path.has_value()) {
            EXPECT_EQ(e.path->display().find('\\'), std::string::npos)
                << "backslash leaked into " << e.path->display();
        }
    }
}

TEST_F(WatcherEvents, EventsCarryAnObservationTime) {
    const auto before = std::chrono::steady_clock::now();
    tmp_.write("timed.txt", "x");
    ASSERT_TRUE(collector_.wait_for_event(EventKind::Created, "timed.txt"));
    for (const auto& e : collector_.snapshot()) {
        EXPECT_GE(e.observed_at, before);
    }
}

TEST_F(WatcherEvents, NoEventsArriveAfterStop) {
    tmp_.write("a.txt", "x");
    ASSERT_TRUE(collector_.wait_for_event(EventKind::Created, "a.txt"));

    watcher_->stop();
    const std::size_t after_stop = collector_.count();

    // Changes made once stop() has returned must reach nobody.
    for (int i = 0; i < 20; ++i) {
        tmp_.write("post_" + std::to_string(i) + ".txt", "x");
    }
    std::this_thread::sleep_for(500ms);
    EXPECT_EQ(collector_.count(), after_stop);
}

TEST_F(WatcherEvents, SurvivesABurstOfChanges) {
    // Either every file is reported, or an Overflow says events were lost.
    // Silently dropping changes without an Overflow is the failure this
    // guards against (spec section 11.3).
    constexpr int kFiles = 200;
    for (int i = 0; i < kFiles; ++i) {
        tmp_.write("burst_" + std::to_string(i) + ".txt", "payload");
    }

    EXPECT_TRUE(collector_.wait_for([](const std::vector<FileEvent>& events) {
        const bool overflowed = std::any_of(
            events.begin(), events.end(),
            [](const FileEvent& e) { return e.kind == EventKind::Overflow; });
        return overflowed || events.size() >= kFiles;
    })) << "burst produced neither full coverage nor an overflow signal; "
           "events were lost silently";
}

#endif  // _WIN32

}  // namespace

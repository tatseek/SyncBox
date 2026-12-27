#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <vector>

#include "syncbox/watcher/event_debouncer.hpp"

namespace {

using namespace std::chrono_literals;
using syncbox::watcher::DebounceOptions;
using syncbox::watcher::EventDebouncer;
using syncbox::watcher::EventKind;
using syncbox::watcher::FileEvent;
using Clock = EventDebouncer::Clock;

/// Fixed origin so every test reasons about explicit offsets rather than
/// wall-clock time. No sleeping anywhere in this file.
const Clock::time_point kT0{};

[[nodiscard]] Clock::time_point at(std::chrono::milliseconds offset) {
    return kT0 + offset;
}

[[nodiscard]] FileEvent make(EventKind kind, std::string_view path,
                             std::chrono::milliseconds offset = 0ms) {
    FileEvent event;
    event.kind = kind;
    event.path = *syncbox::models::RelativePath::make(path);
    event.observed_at = at(offset);
    return event;
}

[[nodiscard]] FileEvent make_rename(std::string_view from, std::string_view to,
                                    std::chrono::milliseconds offset = 0ms) {
    FileEvent event;
    event.kind = EventKind::Renamed;
    event.old_path = *syncbox::models::RelativePath::make(from);
    event.path = *syncbox::models::RelativePath::make(to);
    event.observed_at = at(offset);
    return event;
}

// --- the problem this exists to solve --------------------------------------

TEST(EventDebouncer, CollapsesTheDuplicateEventsOneSaveProduces) {
    // Observed from the real watcher: a single save emits created+modified.
    EventDebouncer debouncer;
    EXPECT_TRUE(debouncer.offer(make(EventKind::Created, "a.txt"), at(0ms)).empty());
    EXPECT_TRUE(debouncer.offer(make(EventKind::Modified, "a.txt"), at(5ms)).empty());
    EXPECT_EQ(debouncer.pending(), 1u);

    const auto ready = debouncer.poll(at(400ms));
    ASSERT_EQ(ready.size(), 1u);
    EXPECT_EQ(ready[0].kind, EventKind::Created);
    EXPECT_EQ(ready[0].path->display(), "a.txt");
}

TEST(EventDebouncer, DropsCreateThenDeletePairs) {
    // Editors and compilers produce these constantly. Propagating them means
    // queueing uploads for files that no longer exist.
    EventDebouncer debouncer;
    (void)debouncer.offer(make(EventKind::Created, "temp.swp"), at(0ms));
    (void)debouncer.offer(make(EventKind::Deleted, "temp.swp"), at(10ms));

    EXPECT_EQ(debouncer.pending(), 0u);
    EXPECT_TRUE(debouncer.poll(at(5000ms)).empty());
}

// --- coalescing rules ------------------------------------------------------

TEST(EventDebouncer, ModifiedThenModifiedStaysOne) {
    EventDebouncer debouncer;
    for (int i = 0; i < 10; ++i) {
        (void)debouncer.offer(make(EventKind::Modified, "a.txt"),
                              at(std::chrono::milliseconds{i * 5}));
    }
    EXPECT_EQ(debouncer.pending(), 1u);
    const auto ready = debouncer.poll(at(1000ms));
    ASSERT_EQ(ready.size(), 1u);
    EXPECT_EQ(ready[0].kind, EventKind::Modified);
}

TEST(EventDebouncer, ModifiedThenDeletedBecomesDeleted) {
    EventDebouncer debouncer;
    (void)debouncer.offer(make(EventKind::Modified, "a.txt"), at(0ms));
    (void)debouncer.offer(make(EventKind::Deleted, "a.txt"), at(10ms));
    const auto ready = debouncer.poll(at(1000ms));
    ASSERT_EQ(ready.size(), 1u);
    EXPECT_EQ(ready[0].kind, EventKind::Deleted);
}

TEST(EventDebouncer, DeletedThenCreatedBecomesModified) {
    // A replace, not a creation: the engine already knows this path.
    EventDebouncer debouncer;
    (void)debouncer.offer(make(EventKind::Deleted, "a.txt"), at(0ms));
    (void)debouncer.offer(make(EventKind::Created, "a.txt"), at(10ms));
    const auto ready = debouncer.poll(at(1000ms));
    ASSERT_EQ(ready.size(), 1u);
    EXPECT_EQ(ready[0].kind, EventKind::Modified);
}

TEST(EventDebouncer, RenameSupersedesPendingEvents) {
    EventDebouncer debouncer;
    (void)debouncer.offer(make(EventKind::Modified, "new.txt"), at(0ms));
    (void)debouncer.offer(make_rename("old.txt", "new.txt", 10ms), at(10ms));

    const auto ready = debouncer.poll(at(1000ms));
    ASSERT_EQ(ready.size(), 1u);
    EXPECT_EQ(ready[0].kind, EventKind::Renamed);
    ASSERT_TRUE(ready[0].old_path.has_value());
    EXPECT_EQ(ready[0].old_path->display(), "old.txt");
    EXPECT_EQ(ready[0].path->display(), "new.txt");
}

TEST(EventDebouncer, RenamedThenDeletedBecomesDeleted) {
    EventDebouncer debouncer;
    (void)debouncer.offer(make_rename("old.txt", "new.txt", 0ms), at(0ms));
    (void)debouncer.offer(make(EventKind::Deleted, "new.txt"), at(10ms));
    const auto ready = debouncer.poll(at(1000ms));
    ASSERT_EQ(ready.size(), 1u);
    EXPECT_EQ(ready[0].kind, EventKind::Deleted);
    EXPECT_FALSE(ready[0].old_path.has_value());
}

TEST(EventDebouncer, DistinctPathsAreIndependent) {
    EventDebouncer debouncer;
    (void)debouncer.offer(make(EventKind::Created, "a.txt"), at(0ms));
    (void)debouncer.offer(make(EventKind::Modified, "b.txt"), at(0ms));
    (void)debouncer.offer(make(EventKind::Deleted, "c.txt"), at(0ms));
    EXPECT_EQ(debouncer.pending(), 3u);
    EXPECT_EQ(debouncer.poll(at(1000ms)).size(), 3u);
}

TEST(EventDebouncer, PathsDifferingOnlyByCaseCoalesceTogether) {
    // ADR-005: on a case-insensitive filesystem these are one file, so they
    // must not produce two independent events.
    EventDebouncer debouncer;
    (void)debouncer.offer(make(EventKind::Created, "README.md"), at(0ms));
    (void)debouncer.offer(make(EventKind::Modified, "readme.md"), at(5ms));
    EXPECT_EQ(debouncer.pending(), 1u);
    EXPECT_EQ(debouncer.poll(at(1000ms)).size(), 1u);
}

// --- timing ----------------------------------------------------------------

TEST(EventDebouncer, HoldsEventUntilTheQuietPeriodElapses) {
    EventDebouncer debouncer{DebounceOptions{.quiet_period = 300ms,
                                             .max_delay = 2000ms}};
    (void)debouncer.offer(make(EventKind::Modified, "a.txt"), at(0ms));

    EXPECT_TRUE(debouncer.poll(at(100ms)).empty());
    EXPECT_TRUE(debouncer.poll(at(299ms)).empty());
    EXPECT_EQ(debouncer.poll(at(300ms)).size(), 1u);
}

TEST(EventDebouncer, EachEventRestartsTheQuietPeriod) {
    EventDebouncer debouncer{DebounceOptions{.quiet_period = 300ms,
                                             .max_delay = 2000ms}};
    (void)debouncer.offer(make(EventKind::Modified, "a.txt"), at(0ms));
    (void)debouncer.offer(make(EventKind::Modified, "a.txt"), at(200ms));

    // Would have fired at 300 ms from the first event, but the second reset it.
    EXPECT_TRUE(debouncer.poll(at(400ms)).empty());
    EXPECT_EQ(debouncer.poll(at(500ms)).size(), 1u);
}

TEST(EventDebouncer, MaxDelayPreventsIndefiniteStarvation) {
    // A log being appended to, or a large download in progress, emits events
    // forever. Without a hard ceiling the change would never be reported.
    EventDebouncer debouncer{DebounceOptions{.quiet_period = 300ms,
                                             .max_delay = 1000ms}};
    for (int i = 0; i <= 20; ++i) {
        (void)debouncer.offer(make(EventKind::Modified, "big.log"),
                              at(std::chrono::milliseconds{i * 100}));
    }
    // Continuous events, never 300 ms of quiet -- but max_delay fires it.
    EXPECT_EQ(debouncer.poll(at(1000ms)).size(), 1u);
}

TEST(EventDebouncer, NextDeadlineReportsWhenWorkIsReady) {
    EventDebouncer debouncer{DebounceOptions{.quiet_period = 300ms,
                                             .max_delay = 2000ms}};
    EXPECT_FALSE(debouncer.next_deadline().has_value());

    (void)debouncer.offer(make(EventKind::Modified, "a.txt"), at(0ms));
    const auto deadline = debouncer.next_deadline();
    ASSERT_TRUE(deadline.has_value());
    EXPECT_EQ(*deadline, at(300ms));

    (void)debouncer.poll(at(300ms));
    EXPECT_FALSE(debouncer.next_deadline().has_value());
}

TEST(EventDebouncer, NextDeadlineIsTheEarliestPending) {
    EventDebouncer debouncer{DebounceOptions{.quiet_period = 300ms,
                                             .max_delay = 2000ms}};
    (void)debouncer.offer(make(EventKind::Modified, "early.txt"), at(0ms));
    (void)debouncer.offer(make(EventKind::Modified, "late.txt"), at(100ms));
    EXPECT_EQ(*debouncer.next_deadline(), at(300ms));
}

TEST(EventDebouncer, PollEmitsOnlyMaturedEntries) {
    EventDebouncer debouncer{DebounceOptions{.quiet_period = 300ms,
                                             .max_delay = 2000ms}};
    (void)debouncer.offer(make(EventKind::Modified, "early.txt"), at(0ms));
    (void)debouncer.offer(make(EventKind::Modified, "late.txt"), at(200ms));

    const auto ready = debouncer.poll(at(350ms));
    ASSERT_EQ(ready.size(), 1u);
    EXPECT_EQ(ready[0].path->display(), "early.txt");
    EXPECT_EQ(debouncer.pending(), 1u);
}

// --- overflow --------------------------------------------------------------

TEST(EventDebouncer, OverflowBypassesDebouncingAndFlushesPending) {
    EventDebouncer debouncer;
    (void)debouncer.offer(make(EventKind::Created, "a.txt", 0ms), at(0ms));
    (void)debouncer.offer(make(EventKind::Modified, "b.txt", 1ms), at(1ms));

    const auto immediate = debouncer.offer(FileEvent::overflow(at(2ms)), at(2ms));

    // Pending events are emitted before the overflow rather than discarded:
    // if the rescan is delayed, dropping them would lose a change.
    ASSERT_EQ(immediate.size(), 3u);
    EXPECT_EQ(immediate[0].path->display(), "a.txt");
    EXPECT_EQ(immediate[1].path->display(), "b.txt");
    EXPECT_EQ(immediate[2].kind, EventKind::Overflow);
    EXPECT_EQ(debouncer.pending(), 0u);
}

TEST(EventDebouncer, OverflowWithNothingPendingEmitsOnlyItself) {
    EventDebouncer debouncer;
    const auto immediate = debouncer.offer(FileEvent::overflow(at(0ms)), at(0ms));
    ASSERT_EQ(immediate.size(), 1u);
    EXPECT_EQ(immediate[0].kind, EventKind::Overflow);
}

// --- shutdown --------------------------------------------------------------

TEST(EventDebouncer, DrainEmitsEverythingRegardlessOfTiming) {
    // Spec 17.5: pending work is persisted on shutdown, not discarded.
    EventDebouncer debouncer;
    (void)debouncer.offer(make(EventKind::Created, "a.txt", 0ms), at(0ms));
    (void)debouncer.offer(make(EventKind::Modified, "b.txt", 1ms), at(1ms));

    const auto drained = debouncer.drain();
    EXPECT_EQ(drained.size(), 2u);
    EXPECT_EQ(debouncer.pending(), 0u);
}

TEST(EventDebouncer, DrainOnEmptyIsEmpty) {
    EventDebouncer debouncer;
    EXPECT_TRUE(debouncer.drain().empty());
}

// --- ordering --------------------------------------------------------------

TEST(EventDebouncer, OutputIsOrderedDeterministically) {
    EventDebouncer debouncer;
    for (const auto* name : {"z.txt", "a.txt", "m.txt", "b.txt"}) {
        (void)debouncer.offer(make(EventKind::Modified, name, 0ms), at(0ms));
    }
    const auto ready = debouncer.poll(at(1000ms));
    ASSERT_EQ(ready.size(), 4u);
    // Same observed_at, so ordering falls back to normalized path.
    EXPECT_EQ(ready[0].path->display(), "a.txt");
    EXPECT_EQ(ready[1].path->display(), "b.txt");
    EXPECT_EQ(ready[2].path->display(), "m.txt");
    EXPECT_EQ(ready[3].path->display(), "z.txt");
}

// --- defaults --------------------------------------------------------------

TEST(EventDebouncer, DefaultOptionsAreSane) {
    const EventDebouncer debouncer;
    EXPECT_GT(debouncer.options().quiet_period, 0ms);
    EXPECT_GT(debouncer.options().max_delay, debouncer.options().quiet_period)
        << "max_delay must exceed quiet_period or it would fire first always";
}

}  // namespace

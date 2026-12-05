// ============================================================================
// test_events.cpp
// Unit tests for saber::event public API
//   - EventCallback construction and event-kind deduction
//   - EventManager::Make()
//   - EventManager::Register<>() (consume + observe overloads)
//   - EventManager::Unregister()
//   - EventManager::Notify<>()
//
// Framework: Catch2 v3
// Standard:  C++17
// ============================================================================

#include <catch2/catch_test_macros.hpp>

#include "saber/events/event_manager.hpp"

#include <atomic>
#include <thread>
#include <tuple>
#include <typeindex>
#include <utility>
#include <vector>

namespace events_unittest {

// ============================================================================
// Test event types
// ============================================================================

struct DamageEvent
{
    int mAmount{};
};

struct HealEvent
{
    int mAmount{};
};

struct EmptyEvent {};

struct TestSender
{
    int mId{};
};

static TestSender sender{};

// Convenience alias
using namespace saber;
using namespace saber::events;

// ============================================================================
// Helpers
// ============================================================================

template<typename EventType>
EventCallback MakeLoggingCallback(std::vector<int>& outLog)
{
    return EventCallback([&outLog](const TestSender&, const EventType& inEvent)
    {
        outLog.push_back(inEvent.mAmount);
    });
}

// ============================================================================
// SECTION: EventCallback
// ============================================================================

TEST_CASE("EventCallback wraps callbacks for EventManager dispatch", "[EventCallback]")
{
    SECTION("Callback invoked with correct event value")
    {
        auto manager = EventManager::Make();
        int received = -1;
        auto token = manager->Register(EventCallback([&received](const TestSender&, const DamageEvent& e)
        {
            received = e.mAmount;
        }));

        manager->Notify(sender, DamageEvent{42});

        REQUIRE(received == 42);
        manager->Unregister(token);
    }

    SECTION("Event kind is deduced from the callback arguments")
    {
        const auto callback = EventCallback([](const TestSender&, const DamageEvent&) {});

        REQUIRE((callback.GetEventKind() == std::type_index{typeid(std::tuple<TestSender&, const DamageEvent&>)}));
    }

    SECTION("Const EventCallback can be registered and dispatched")
    {
        auto manager = EventManager::Make();
        int received = -1;
        const auto callback = EventCallback([&received](const TestSender&, const DamageEvent& e)
        {
            received = e.mAmount;
        });
        auto token = manager->Register(callback);

        manager->Notify(sender, DamageEvent{7});

        REQUIRE(received == 7);
        manager->Unregister(token);
    }

    SECTION("Callback captures mutable state correctly across multiple notifications")
    {
        auto manager = EventManager::Make();
        int callCount = 0;
        auto token = manager->Register(EventCallback([&callCount](const TestSender&, const DamageEvent&)
        {
            ++callCount;
        }));

        manager->Notify(sender, DamageEvent{});
        manager->Notify(sender, DamageEvent{});
        manager->Notify(sender, DamageEvent{});

        REQUIRE(callCount == 3);
        manager->Unregister(token);
    }

    SECTION("EventCallback is copy-constructible")
    {
        auto manager = EventManager::Make();
        int received = 0;
        const auto original = EventCallback([&received](const TestSender&, const DamageEvent& e)
        {
            received = e.mAmount;
        });

        EventCallback copy = original;
        auto token = manager->Register(std::move(copy));
        manager->Notify(sender, DamageEvent{55});

        REQUIRE(received == 55);
        manager->Unregister(token);
    }

    SECTION("EventCallback is move-constructible")
    {
        auto manager = EventManager::Make();
        int received = 0;
        auto original = EventCallback([&received](const TestSender&, const DamageEvent& e)
        {
            received = e.mAmount;
        });

        EventCallback moved = std::move(original);
        auto token = manager->Register(std::move(moved));
        manager->Notify(sender, DamageEvent{88});

        REQUIRE(received == 88);
        manager->Unregister(token);
    }
}

// ============================================================================
// SECTION: EventManager factory
// ============================================================================

TEST_CASE("EventManager::Make returns a non-null manager", "[EventManager]")
{
    auto manager = EventManager::Make();
    REQUIRE(manager != nullptr);
}

TEST_CASE("EventManager::Make returns independent instances", "[EventManager]")
{
    auto m1 = EventManager::Make();
    auto m2 = EventManager::Make();
    REQUIRE(m1 != m2);
}

TEST_CASE("Event tokens are globally unique across event managers", "[EventManager][Token]")
{
    auto singleManager = EventManager::Make();
    auto parallelManager = EventManager::Make(ThreadingPolicy::kParallel);
    std::vector<int> log;

    const auto singleToken = singleManager->Register(MakeLoggingCallback<DamageEvent>(log));
    const auto parallelToken = parallelManager->Register(MakeLoggingCallback<DamageEvent>(log));

    REQUIRE(singleToken != parallelToken);

    singleManager->Unregister(singleToken);
    parallelManager->Unregister(parallelToken);
}

TEST_CASE("Unregister rejects tokens not owned by the event manager", "[EventManager][Token]")
{
    auto manager = EventManager::Make();
    auto parallelManager = EventManager::Make(ThreadingPolicy::kParallel);
    std::vector<int> log;
    const auto token = manager->Register(MakeLoggingCallback<DamageEvent>(log));

    REQUIRE_THROWS_AS(parallelManager->Unregister(token), saber::Exception);

    manager->Unregister(token);
    REQUIRE_THROWS_AS(manager->Unregister(token), saber::Exception);

    const auto parallelToken = parallelManager->Register(MakeLoggingCallback<DamageEvent>(log));
    parallelManager->Unregister(parallelToken);
    REQUIRE_THROWS_AS(parallelManager->Unregister(parallelToken), saber::Exception);
}

TEST_CASE("Parallel EventManager dispatches concurrent notifications", "[EventManager][Parallel]")
{
    auto manager = EventManager::Make(ThreadingPolicy::kParallel);
    std::atomic<int> callCount{0};

    auto token = manager->Register(
        EventCallback([&callCount](const TestSender&, const DamageEvent&)
        {
            callCount.fetch_add(1, std::memory_order_relaxed);
        }));

    constexpr int kThreadCount = 8;
    constexpr int kNotificationsPerThread = 32;
    std::vector<std::thread> threads;
    threads.reserve(kThreadCount);

    for (int threadIndex = 0; threadIndex < kThreadCount; ++threadIndex)
    {
        threads.emplace_back([&manager, threadIndex]
        {
            for (int notificationIndex = 0; notificationIndex < kNotificationsPerThread; ++notificationIndex)
            {
                manager->Notify(sender, DamageEvent{threadIndex + notificationIndex});
            }
        });
    }

    for (auto& thread : threads)
        thread.join();

    REQUIRE(callCount.load(std::memory_order_relaxed) == kThreadCount * kNotificationsPerThread);
    manager->Unregister(token);
}

TEST_CASE("Parallel EventManager supports concurrent registration", "[EventManager][Parallel]")
{
    auto manager = EventManager::Make(ThreadingPolicy::kParallel);
    std::atomic<int> callCount{0};

    constexpr int kThreadCount = 8;
    constexpr int kRegistrationsPerThread = 32;
    std::vector<std::thread> threads;
    threads.reserve(kThreadCount);

    for (int threadIndex = 0; threadIndex < kThreadCount; ++threadIndex)
    {
        threads.emplace_back([&manager, &callCount]
        {
            for (int registrationIndex = 0; registrationIndex < kRegistrationsPerThread; ++registrationIndex)
            {
                (void)manager->Register(
                    EventCallback([&callCount](const TestSender&, const DamageEvent&)
                    {
                        callCount.fetch_add(1, std::memory_order_relaxed);
                    }));
            }
        });
    }

    for (auto& thread : threads)
        thread.join();

    manager->Notify(sender, DamageEvent{});

    REQUIRE(callCount.load(std::memory_order_relaxed) == kThreadCount * kRegistrationsPerThread);
}

// ============================================================================
// SECTION: Register + Notify (basic dispatch)
// ============================================================================

TEST_CASE("Notify dispatches to a single registered callback", "[Register][Notify]")
{
    auto manager = EventManager::Make();
    std::vector<int> log;

    auto token = manager->Register(MakeLoggingCallback<DamageEvent>(log));

    manager->Notify(sender, DamageEvent{10});

    REQUIRE(log.size() == 1);
    REQUIRE(log[0] == 10);

    manager->Unregister(token);
}

TEST_CASE("Notify dispatches to multiple callbacks registered for the same event type", "[Register][Notify]")
{
    auto manager = EventManager::Make();
    std::vector<int> logA, logB;

    auto tA = manager->Register(MakeLoggingCallback<DamageEvent>(logA));
    auto tB = manager->Register(MakeLoggingCallback<DamageEvent>(logB));

    manager->Notify(sender, DamageEvent{25});

    REQUIRE(logA.size() == 1);
    REQUIRE(logA[0] == 25);
    REQUIRE(logB.size() == 1);
    REQUIRE(logB[0] == 25);

    manager->Unregister(tA);
    manager->Unregister(tB);
}

TEST_CASE("Notify does NOT dispatch to callbacks registered for a different event type", "[Register][Notify]")
{
    auto manager = EventManager::Make();
    std::vector<int> damageLog, healLog;

    auto tDmg  = manager->Register(MakeLoggingCallback<DamageEvent>(damageLog));
    auto tHeal = manager->Register(MakeLoggingCallback<HealEvent>(healLog));

    manager->Notify(sender, DamageEvent{5});

    REQUIRE(damageLog.size() == 1);
    REQUIRE(healLog.empty());

    manager->Unregister(tDmg);
    manager->Unregister(tHeal);
}

TEST_CASE("Notify with no registered callbacks is a no-op", "[Notify]")
{
    auto manager = EventManager::Make();
    REQUIRE_NOTHROW(manager->Notify(sender, DamageEvent{99}));
}

TEST_CASE("Notify delivers correct event data (field values preserved)", "[Notify]")
{
    auto manager = EventManager::Make();
    int capturedAmount = -1;

    auto token = manager->Register(
        EventCallback([&capturedAmount](const TestSender&, const DamageEvent& e)
        {
            capturedAmount = e.mAmount;
        }));

    manager->Notify(sender, DamageEvent{1337});

    REQUIRE(capturedAmount == 1337);
    manager->Unregister(token);
}

TEST_CASE("Notify can fire the same event type multiple times", "[Notify]")
{
    auto manager = EventManager::Make();
    std::vector<int> log;
    auto token = manager->Register(MakeLoggingCallback<DamageEvent>(log));

    manager->Notify(sender, DamageEvent{1});
    manager->Notify(sender, DamageEvent{2});
    manager->Notify(sender, DamageEvent{3});

    REQUIRE(log == std::vector<int>{1, 2, 3});
    manager->Unregister(token);
}

TEST_CASE("Notify can fire different event types independently", "[Notify]")
{
    auto manager = EventManager::Make();
    std::vector<int> damageLog, healLog;

    auto tDmg  = manager->Register(MakeLoggingCallback<DamageEvent>(damageLog));
    auto tHeal = manager->Register(MakeLoggingCallback<HealEvent>(healLog));

    manager->Notify(sender, DamageEvent{10});
    manager->Notify(sender, HealEvent{20});

    REQUIRE(damageLog == std::vector<int>{10});
    REQUIRE(healLog == std::vector<int>{20});

    manager->Unregister(tDmg);
    manager->Unregister(tHeal);
}

// ============================================================================
// SECTION: Register overloads (consume vs. observe)
// ============================================================================

TEST_CASE("Register rvalue overload (consume) — callback fires correctly", "[Register]")
{
    auto manager = EventManager::Make();
    bool fired = false;

    auto cb = EventCallback([&fired](const TestSender&, const DamageEvent&)
    {
        fired = true;
    });

    auto token = manager->Register(std::move(cb));
    manager->Notify(sender, DamageEvent{});

    REQUIRE(fired);
    manager->Unregister(token);
}

TEST_CASE("Register const-ref overload (observe) — callback fires correctly", "[Register]")
{
    auto manager = EventManager::Make();
    bool fired = false;

    const auto cb = EventCallback([&fired](const TestSender&, const DamageEvent&)
    {
        fired = true;
    });

    auto token = manager->Register(cb);
    manager->Notify(sender, DamageEvent{});

    REQUIRE(fired);
    manager->Unregister(token);
}

TEST_CASE("Register const-ref overload does not consume the original callback", "[Register]")
{
    auto manager = EventManager::Make();
    int callCount = 0;

    const auto cb = EventCallback([&callCount](const TestSender&, const DamageEvent&)
    {
        ++callCount;
    });

    auto token = manager->Register(cb);
    auto secondToken = manager->Register(cb);

    manager->Notify(sender, DamageEvent{});

    REQUIRE(callCount == 2);
    manager->Unregister(secondToken);
    manager->Unregister(token);
}

TEST_CASE("Register returns distinct tokens for each registration", "[Register]")
{
    auto manager = EventManager::Make();
    std::vector<int> log;

    auto t1 = manager->Register(MakeLoggingCallback<DamageEvent>(log));
    auto t2 = manager->Register(MakeLoggingCallback<DamageEvent>(log));
    auto t3 = manager->Register(MakeLoggingCallback<DamageEvent>(log));

    REQUIRE(t1 != t2);
    REQUIRE(t2 != t3);
    REQUIRE(t1 != t3);

    manager->Unregister(t1);
    manager->Unregister(t2);
    manager->Unregister(t3);
}

TEST_CASE("Same callback can be registered multiple times, each fires independently", "[Register]")
{
    auto manager = EventManager::Make();
    int callCount = 0;

    const auto cb = EventCallback([&callCount](const TestSender&, const DamageEvent&)
    {
        ++callCount;
    });

    auto t1 = manager->Register(cb);
    auto t2 = manager->Register(cb);

    manager->Notify(sender, DamageEvent{});

    REQUIRE(callCount == 2);

    manager->Unregister(t1);
    manager->Unregister(t2);
}

// ============================================================================
// SECTION: Unregister
// ============================================================================

TEST_CASE("Unregister prevents the callback from firing on subsequent Notify", "[Unregister]")
{
    auto manager = EventManager::Make();
    std::vector<int> log;

    auto token = manager->Register(MakeLoggingCallback<DamageEvent>(log));
    manager->Notify(sender, DamageEvent{1});

    manager->Unregister(token);
    manager->Notify(sender, DamageEvent{2});

    REQUIRE(log.size() == 1);
    REQUIRE(log[0] == 1);
}

TEST_CASE("Unregistering one token does not affect other registered callbacks", "[Unregister]")
{
    auto manager = EventManager::Make();
    std::vector<int> logA, logB;

    auto tA = manager->Register(MakeLoggingCallback<DamageEvent>(logA));
    auto tB = manager->Register(MakeLoggingCallback<DamageEvent>(logB));

    manager->Unregister(tA);

    manager->Notify(sender, DamageEvent{7});

    REQUIRE(logA.empty());
    REQUIRE(logB.size() == 1);
    REQUIRE(logB[0] == 7);

    manager->Unregister(tB);
}

TEST_CASE("Unregister of the only remaining callback leaves manager in clean notify-safe state", "[Unregister]")
{
    auto manager = EventManager::Make();
    std::vector<int> log;

    auto token = manager->Register(MakeLoggingCallback<DamageEvent>(log));
    manager->Unregister(token);

    REQUIRE_NOTHROW(manager->Notify(sender, DamageEvent{42}));
    REQUIRE(log.empty());
}

TEST_CASE("Unregister throws for an already-removed token", "[Unregister]")
{
    auto manager = EventManager::Make();
    std::vector<int> log;

    auto token = manager->Register(MakeLoggingCallback<DamageEvent>(log));
    manager->Unregister(token);

    REQUIRE_THROWS_AS(manager->Unregister(token), saber::Exception);
}

TEST_CASE("Unregister middle element — remaining callbacks still fire", "[Unregister]")
{
    auto manager = EventManager::Make();
    std::vector<int> logA, logB, logC;

    auto tA = manager->Register(MakeLoggingCallback<DamageEvent>(logA));
    auto tB = manager->Register(MakeLoggingCallback<DamageEvent>(logB));
    auto tC = manager->Register(MakeLoggingCallback<DamageEvent>(logC));

    manager->Unregister(tB);

    manager->Notify(sender, DamageEvent{3});

    REQUIRE(logA.size() == 1);
    REQUIRE(logB.empty());
    REQUIRE(logC.size() == 1);

    manager->Unregister(tA);
    manager->Unregister(tC);
}

TEST_CASE("Unregister first element — remaining callbacks still fire", "[Unregister]")
{
    auto manager = EventManager::Make();
    std::vector<int> logA, logB;

    auto tA = manager->Register(MakeLoggingCallback<DamageEvent>(logA));
    auto tB = manager->Register(MakeLoggingCallback<DamageEvent>(logB));

    manager->Unregister(tA);

    manager->Notify(sender, DamageEvent{9});

    REQUIRE(logA.empty());
    REQUIRE(logB.size() == 1);

    manager->Unregister(tB);
}

// ============================================================================
// SECTION: Register + Unregister interleaving
// ============================================================================

TEST_CASE("Re-registering after unregister works correctly", "[Register][Unregister]")
{
    auto manager = EventManager::Make();
    std::vector<int> log;

    auto t1 = manager->Register(MakeLoggingCallback<DamageEvent>(log));
    manager->Notify(sender, DamageEvent{1});
    manager->Unregister(t1);

    auto t2 = manager->Register(MakeLoggingCallback<DamageEvent>(log));
    manager->Notify(sender, DamageEvent{2});
    manager->Unregister(t2);

    REQUIRE(log == std::vector<int>{1, 2});
}

TEST_CASE("Interleaved register/unregister across event types is isolated", "[Register][Unregister]")
{
    auto manager = EventManager::Make();
    std::vector<int> damageLog, healLog;

    auto tDmg  = manager->Register(MakeLoggingCallback<DamageEvent>(damageLog));
    auto tHeal = manager->Register(MakeLoggingCallback<HealEvent>(healLog));

    manager->Unregister(tDmg);

    manager->Notify(sender, DamageEvent{5});
    manager->Notify(sender, HealEvent{10});

    REQUIRE(damageLog.empty());
    REQUIRE(healLog == std::vector<int>{10});

    manager->Unregister(tHeal);
}

// ============================================================================
// SECTION: Edge cases
// ============================================================================

TEST_CASE("EmptyEvent (no data fields) can be registered and notified", "[EdgeCase]")
{
    auto manager = EventManager::Make();
    bool fired = false;

    auto token = manager->Register(
        EventCallback([&fired](const TestSender&, const EmptyEvent&)
        {
            fired = true;
        }));

    manager->Notify<TestSender, EmptyEvent>(sender, EmptyEvent{});

    REQUIRE(fired);
    manager->Unregister(token);
}

TEST_CASE("Large number of registrations all fire correctly", "[EdgeCase]")
{
    auto manager = EventManager::Make();
    constexpr int kCount = 500;
    int totalFired = 0;

    std::vector<EventManager::Token> tokens;
    tokens.reserve(kCount);

    for (int i = 0; i < kCount; ++i)
    {
        tokens.push_back(manager->Register(
            EventCallback([&totalFired](const TestSender&, const DamageEvent&)
            {
                ++totalFired;
            })));
    }

    manager->Notify(sender, DamageEvent{1});
    REQUIRE(totalFired == kCount);

    for (auto& t : tokens)
        manager->Unregister(t);
}

TEST_CASE("All callbacks unregistered in reverse order — no crashes or missed callbacks mid-way", "[EdgeCase]")
{
    auto manager = EventManager::Make();
    std::vector<int> log;
    constexpr int kCount = 10;

    std::vector<EventManager::Token> tokens;
    tokens.reserve(kCount);

    for (int i = 0; i < kCount; ++i)
        tokens.push_back(manager->Register(MakeLoggingCallback<DamageEvent>(log)));

    for (int i = kCount - 1; i >= 0; --i)
        manager->Unregister(tokens[i]);

    manager->Notify(sender, DamageEvent{99});
    REQUIRE(log.empty());
}

// ============================================================================
// SECTION: EventManager::TokenHandler (RAII registration)
// ============================================================================

TEST_CASE("TokenHandler unregisters on scope exit", "[TokenHandler]")
{
    auto manager = EventManager::Make();
    std::vector<int> log;

    SECTION("Const callback overload copies and registers the callback")
    {
        int callCount = 0;
        const auto callback = EventCallback([&callCount](const TestSender&, const DamageEvent&)
        {
            ++callCount;
        });

        auto firstHandler = manager->Register(UsingRAII{}, callback);
        REQUIRE(static_cast<bool>(firstHandler));

        manager->Notify(sender, DamageEvent{});
        REQUIRE(callCount == 1);

        auto secondHandler = manager->Register(UsingRAII{}, callback);
        REQUIRE(static_cast<bool>(secondHandler));

        manager->Notify(sender, DamageEvent{});
        REQUIRE(callCount == 3);
    }

    SECTION("Callback fires while handler is alive, and not after it dies")
    {
        {
            auto handler = manager->Register(UsingRAII{}, MakeLoggingCallback<DamageEvent>(log));
            REQUIRE(static_cast<bool>(handler));

            manager->Notify(sender, DamageEvent{7});
            REQUIRE(log == std::vector<int>{7});
        } // handler dtor: Unregister()

        manager->Notify(sender, DamageEvent{8});
        REQUIRE(log == std::vector<int>{7}); // Unchanged
    }

    SECTION("Reset() unregisters early and is idempotent")
    {
        auto handler = manager->Register(UsingRAII{}, MakeLoggingCallback<DamageEvent>(log));

        handler.Reset();
        REQUIRE_FALSE(static_cast<bool>(handler));

        handler.Reset(); // Second Reset() must be a NOP
        manager->Notify(sender, DamageEvent{9});
        REQUIRE(log.empty());
    }

    SECTION("TokenHandler is movable but not copyable")
    {
        using TokenHandler = EventManager::TokenHandler;
        STATIC_REQUIRE(!std::is_copy_constructible_v<TokenHandler>);
        STATIC_REQUIRE(!std::is_copy_assignable_v<TokenHandler>);
        STATIC_REQUIRE(std::is_move_constructible_v<TokenHandler>);
        STATIC_REQUIRE(std::is_move_assignable_v<TokenHandler>);

        // No heap allocation: the Token lives inside the handler
        STATIC_REQUIRE(sizeof(TokenHandler) < 64);
    }

    SECTION("Move construct transfers ownership")
    {
        auto handler = manager->Register(UsingRAII{}, MakeLoggingCallback<DamageEvent>(log));

        auto moved = std::move(handler);
        REQUIRE(static_cast<bool>(handler));
        REQUIRE(static_cast<bool>(moved));

        manager->Notify(sender, DamageEvent{1});
        REQUIRE(log == std::vector<int>{1}); // Moved-from handler did not unregister
    }

    SECTION("Move assign unregisters the target's previous registration")
    {
        std::vector<int> otherLog;
        auto first = manager->Register(UsingRAII{}, MakeLoggingCallback<DamageEvent>(log));
        auto second = manager->Register(UsingRAII{}, MakeLoggingCallback<DamageEvent>(otherLog));

        first = std::move(second); // `first`'s registration is dropped here
        REQUIRE(static_cast<bool>(second));

        manager->Notify(sender, DamageEvent{5});
        REQUIRE(log.empty());
        REQUIRE(otherLog == std::vector<int>{5});
    }

    SECTION("Default constructed TokenHandler is empty and harmless")
    {
        EventManager::TokenHandler handler{};
        REQUIRE(!static_cast<bool>(handler));

        handler = manager->Register(UsingRAII{}, MakeLoggingCallback<DamageEvent>(log));
        REQUIRE(static_cast<bool>(handler));
    }
}

} // namespace events_unittest

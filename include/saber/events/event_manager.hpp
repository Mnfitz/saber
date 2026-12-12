#ifndef SABER_EVENTS_EVENTMANAGER_HPP
#define SABER_EVENTS_EVENTMANAGER_HPP

// saber
#include "saber/config.hpp"
#include "saber/exception.hpp"
#include "saber/utility.hpp"
#include "saber/raii/resource_handler.hpp"

// std
#include <algorithm>
#include <any>
#include <atomic>
#include <cstdint>
#include <execution>
#include <iostream>
#include <memory>
#include <mutex>
#include <tuple>
#include <typeindex>
#include <type_traits>
#include <utility>
#include <vector>

namespace saber {

// REVISIT j3fitz 29nov2026: Consider moving `UsingRAII` and `ThreadingPolicy`
// to another header, since they are not specific to EventManager.
// Either "saber/utility.hpp" or a new, more general, header file.

/// @brief Tag selecting the RAII-returning EventManager::Register overload.
struct UsingRAII {};

/// @brief Controls how an EventManager dispatches matching callbacks.
enum class ThreadingPolicy
{
	/// @brief Invoke callbacks sequentially; concurrent manager access is not supported.
	kSingle,
	/// @brief Invoke matching callbacks in parallel; callback order is unspecified and callback state must be synchronized.
	kParallel
};

namespace events {

class EventManager;
using EventToken = TaggedType<uint64_t, EventManager>;

} // namespace events
} // namespace saber

// --- Deleter specialization: declare only, don't define the body yet ---
namespace saber::raii {

// SABER-76: "Create RAII handler for EventManager::Register"
// An EventToken is a value, not a pointer, so there is nothing for ReferenceHandler
// to hold a `EventToken*` to. Instead we hand ReferenceHandler a custom handle type
// via the nested `pointer` typedef below; ReferenceHandler (really std::unique_ptr)
// then stores that handle *by value*, so the token needs no heap allocation.
template<>
struct ResourceDeleter<events::EventToken>
{
public:
	// A default constructed Deleter has no EventManager, and so does nothing.
	// This is what makes a default constructed (empty) TokenHandler possible.
	constexpr ResourceDeleter() noexcept = default;

	explicit ResourceDeleter(std::weak_ptr<events::EventManager>&& inEventManager) noexcept :
		mWeakManager{std::move(inEventManager)}
	{
		// This space intentionally blank
	}

	// Declaration only — EventManager is still incomplete here, which is fine
	// because we aren't calling any of its members yet.
	void operator()(events::EventToken& inEventToken) const noexcept;

private:
	std::weak_ptr<events::EventManager> mWeakManager{};
}; // struct ResourceDeleter

} // namespace saber::raii

namespace saber::events {
namespace detail {

template<typename ...Args>
struct EventArgsTraits
{
	using ValueType = std::tuple<Args...>;
	inline static const std::type_index kTypeIndex = typeid(ValueType);
}; // struct EventArgsTraits<>

// Extracts the (sender, event) parameter types from anything that can describe an event signature:
// free-function pointers, member-function pointers, and class types with a single non-template operator().
template<typename A1, typename A2>
struct CallableArgs
{
	using Arg1Type = std::decay_t<A1>;
	using Arg2Type = std::decay_t<A2>;
}; // struct CallableArgs<>

// Primary template: class types (lambdas, functors) forward to the specialization for their operator().
template<typename T>
struct CallableTraits : public CallableTraits<decltype(&T::operator())>
{
	// This space intentionally blank
}; // struct CallableTraits<>

// Free functions. Since C++17 `noexcept` is part of the function type, so it needs its own specialization.
template<typename R, typename A1, typename A2>
struct CallableTraits<R(*)(A1, A2)> : public CallableArgs<A1, A2> {};

template<typename R, typename A1, typename A2>
struct CallableTraits<R(*)(A1, A2) noexcept> : public CallableArgs<A1, A2> {};

// Member functions. This also covers a lambda's operator(): const for the default lambda,
// non-const for a `mutable` lambda.
template<typename C, typename R, typename A1, typename A2>
struct CallableTraits<R(C::*)(A1, A2)> : public CallableArgs<A1, A2> {};

template<typename C, typename R, typename A1, typename A2>
struct CallableTraits<R(C::*)(A1, A2) const> : public CallableArgs<A1, A2> {};

template<typename C, typename R, typename A1, typename A2>
struct CallableTraits<R(C::*)(A1, A2) noexcept> : public CallableArgs<A1, A2> {};

template<typename C, typename R, typename A1, typename A2>
struct CallableTraits<R(C::*)(A1, A2) const noexcept> : public CallableArgs<A1, A2> {};

inline EventToken GenerateToken()
{
	// Note: Token 0 is a sentinel value for a null token, so the counter starts at 1.
	// Check the value fetch_add returned (not a separate load) so the overflow check is race-free.
	static std::atomic<std::uint64_t> sCounter{1};
	const auto value = sCounter.fetch_add(1, std::memory_order_relaxed);
	SABER_ASSERT(value != 0); // 0 only after wraparound
	return EventToken{value};
}

} // namespace detail

// ------------------------------------------------------------------
#if SABER_PRAGMA(REGION)
#pragma region class EventCallback
#endif

/// @brief Type-erases a callback for one sender and event type so it can be stored and dispatched by an EventManager.
///
/// @details
/// Construct an EventCallback from a callable invocable as `(SenderType&, const EventType&)`. The sender and event
/// types are inferred from the callable's two parameters; they identify the event kind used when the manager routes
/// notifications. The callable's return value is discarded, so `void` is the intended return type. The wrapper owns
/// its stored callable, subject to the callable's own capture semantics. Copying the wrapper copies that callable;
/// moving transfers it. Captured references and raw pointers remain non-owning and must remain valid for every dispatch.
///
/// EventCallback does not expose a public invocation operation. Register it with an EventManager, which supplies
/// the matching sender and event during notification. A parallel EventManager may invoke the same callback
/// concurrently; mutable state accessed by a callback must therefore be synchronized by the callback or its owner.
/// Constructors that bind an object document their distinct ownership and expiration behavior below.
class EventCallback
{
public:
	/// @brief Wraps a free function pointer as an event callback.
	/// @tparam Function Function type pointed to by `inFunction`.
	/// @param inFunction Function to invoke for each matching notification; it must accept the inferred sender and event arguments.
	/// @details The pointer is copied into the wrapper; the function is not owned. Its return value, if any, is ignored.
	template<typename Function,
		typename = std::enable_if_t<std::is_function_v<Function>>>
	EventCallback(Function* inFunction) :
		EventCallback{SignatureTag<detail::CallableTraits<Function*>>{},
			[inFunction](auto& inSender, const auto& inEvent) { inFunction(inSender, inEvent); }}
	{
		// This space intentionally blank
	}

	/// @brief Wraps a member function bound to a non-owning object pointer.
	/// @tparam Object Type of the object receiving the member-function call.
	/// @tparam Method Member-function pointer type.
	/// @param inObject Object on which to invoke `inMethod`; it must remain alive through every dispatch.
	/// @param inMethod Member function to invoke for each matching notification.
	/// @details The object and method pointers are copied; the object is not owned. The member function must accept
	///          the inferred sender and event arguments. Its return value, if any, is ignored.
	template<typename Object, typename Method,
		typename = std::enable_if_t<std::is_member_function_pointer_v<Method>>>
	EventCallback(Object* inObject, Method inMethod) :
		EventCallback{SignatureTag<detail::CallableTraits<Method>>{},
			[inObject, inMethod](auto& inSender, const auto& inEvent) { (inObject->*inMethod)(inSender, inEvent); }}
	{
		// This space intentionally blank
	}

	/// @brief Wraps a member function bound to a shared object; the callback shares ownership of the object.
	/// @tparam Object Type of the object receiving the member-function call.
	/// @tparam Method Member-function pointer type.
	/// @param inObject Shared pointer to the object. An rvalue is moved into the callback; an lvalue is copied.
	///        It is taken by value so that an lvalue does not silently select the weak_ptr overload instead.
	/// @param inMethod Member function to invoke for each matching notification.
	/// @details The callback keeps the object alive as long as this wrapper or a copy retaining the captured shared
	///          pointer exists. The member function must accept the inferred sender and event arguments; its return
	///          value, if any, is ignored.
	template<typename Object, typename Method,
		typename = std::enable_if_t<std::is_member_function_pointer_v<Method>>>
	EventCallback(std::shared_ptr<Object> inObject, Method inMethod) :
		EventCallback{SignatureTag<detail::CallableTraits<Method>>{},
			[object = std::move(inObject), inMethod](auto& inSender, const auto& inEvent)
			{
				((*object).*inMethod)(inSender, inEvent); // std::shared_ptr has no operator->*
			}}
	{
		// This space intentionally blank
	}

	/// @brief Wraps a callback gated by the lifetime of a weakly referenced object.
	/// @tparam Object Type of the weakly referenced object.
	/// @tparam MethodOrLambda Member-function pointer or callable type.
	/// @param ioObject Rvalue weak pointer used to check whether the object is alive at dispatch time.
	/// @param ioMethodOrLambda Member function to invoke on the locked object, or a callable to invoke while the
	///        object is alive. The value is forwarded into the wrapper.
	/// @details If the weak pointer has expired, dispatch is skipped. A member function is called on the locked
	///          object; a callable is invoked with the event arguments and does not receive the object itself. Any
	///          return value is ignored. This wrapper does not keep the object alive between notifications.
	template<typename Object, typename MethodOrLambda>
	EventCallback(std::weak_ptr<Object> ioObject, MethodOrLambda&& ioMethodOrLambda) :
		EventCallback{SignatureTag<detail::CallableTraits<std::decay_t<MethodOrLambda>>>{},
			[weakObject = std::move(ioObject), methodOrLambda = std::forward<MethodOrLambda>(ioMethodOrLambda)]
			(auto& inSender, const auto& inEvent) mutable // mutable: allows a mutable user lambda
			{
				if (auto object = weakObject.lock())
				{
					// decay_t: MethodOrLambda is a reference type when the argument is an lvalue
					constexpr bool isMethod = std::is_member_function_pointer_v<std::decay_t<MethodOrLambda>>;
					if constexpr (isMethod)
					{
						auto& method = methodOrLambda;
						((*object).*method)(inSender, inEvent); // std::shared_ptr has no operator->*
					}
					else // isLambda
					{
						auto& lambda = methodOrLambda;
						lambda(inSender, inEvent);
					}
				}
			}}
	{
		// This space intentionally blank
	}

	/// @brief Wraps a callable whose sender and event argument types determine this callback's event kind.
	/// @tparam Lambda Callable type with a non-overloaded, non-generic call operator accepting the sender and event.
	/// @param ioLambda Callable to store; it is forwarded into the wrapper and may be moved when passed as an rvalue.
	/// @details The callable must be invocable as `(SenderType&, const EventType&)`. Its argument types are deduced
	///          and used for event matching. The callable's return value is ignored; `void` is the intended return
	///          type. Captures follow their normal C++ copy, move, and lifetime semantics.
	///          The constructor only accepts class types other than EventCallback, so copying an EventCallback
	///          uses the copy constructor, and plain functions use the function-pointer overload.
	template<typename Lambda,
		typename SFINAE = std::enable_if_t<std::is_class_v<std::decay_t<Lambda>>
		                    && !std::is_same_v<std::decay_t<Lambda>, EventCallback>>>
	EventCallback(Lambda&& ioLambda) :
		EventCallback{SignatureTag<detail::CallableTraits<std::decay_t<Lambda>>>{}, std::forward<Lambda>(ioLambda)}
	{
		// This space intentionally blank
	}

private:
	// Carries the type that describes the callback's (sender, event) signature separately from the
	// callable that is actually stored. That lets the public constructors store generic adapter
	// lambdas, whose operator() is a template and cannot be inspected directly.
	template<typename Traits>
	struct SignatureTag {};

	// All public constructors delegate here.
	template<typename Traits, typename Callable>
	EventCallback(SignatureTag<Traits>, Callable&& ioCallable) :
		mAnyCallback{std::forward<Callable>(ioCallable)}
	{
		using SenderType = typename Traits::Arg1Type;
		using EventType = typename Traits::Arg2Type;
		using StoredType = std::decay_t<Callable>;
		using ArgsTraits = detail::EventArgsTraits<SenderType&, const EventType&>;

		static_assert(std::is_invocable_v<StoredType&, SenderType&, const EventType&>,
					  "Must be invocable as: callback(SenderType&, const EventType&) -> void");

		// Store static function ptr* to a routine that knows how to invoke
		// the stored callable using the correct argument types
		mInvoker = +[](std::any& inCallback, const std::any& inArgs)
		{
			using ArgsType = typename ArgsTraits::ValueType;
			const auto& [sender, event] = std::any_cast<const ArgsType&>(inArgs);

			auto& callback = std::any_cast<StoredType&>(inCallback);
			callback(sender, event);
		};
		// Store "id" that describes the sender/event args suitable for this callback
		mEventKind = ArgsTraits::kTypeIndex;
	}

public:

	/// @brief Gets the type key used by EventManager to match notifications to this callback.
	/// @return The `std::type_index` for the tuple of the deduced sender and event types.
	/// @details The key identifies a sender/event type pair; it does not expose or invoke the stored callable.
	std::type_index GetEventKind() const
	{
		return mEventKind;
	}

private:
	// Only EventManager is allowed to invoke operator(), since it's the
	// only class that knows the correct contained-types to use for `inAnyArgs`
	friend class EventManager;
	void operator()(const std::any& inAnyArgs) const
	{
		mInvoker(mAnyCallback, inAnyArgs);
	}

private:
	using InvokerType = void(*)(std::any&, const std::any&);

	// The original callable stored with type-erasure so many different
	// callable types can be stored in the same container.
	mutable std::any mAnyCallback{};
	InvokerType mInvoker{};
	std::type_index mEventKind{typeid(void)};
}; // class EventCallback<>

#if SABER_PRAGMA(REGION)
#pragma endregion {}
#endif

// ------------------------------------------------------------------
#if SABER_PRAGMA(REGION)
#pragma region class EventManager
#endif

/// @brief Registers event callbacks and dispatches notifications to callbacks of the matching event kind.
///
/// @details
/// An EventManager maintains registrations as state. Each registration has a unique Token that can be used to
/// unregister it, or a TokenHandler that unregisters it automatically when the handler is reset or destroyed.
/// Registering an lvalue EventCallback copies it; registering an rvalue transfers it. Multiple registrations may
/// use copies of the same callback and each registration is dispatched independently. Unregistering a token removes
/// only its registration; a token must belong to this manager and must not already have been unregistered.
///
/// Notify matches the exact sender/event type pair inferred by EventCallback. It dispatches only to registrations
/// present in the notification's callback-list snapshot; changes made during a notification affect later snapshots.
/// With `ThreadingPolicy::kSingle`, dispatch is sequential and the manager is not intended for concurrent access.
/// With `ThreadingPolicy::kParallel`, matching callbacks may run concurrently and without a defined order; callers
/// must synchronize mutable callback state and any objects accessed concurrently. Do not destroy the manager while
/// another thread is using it.
///
/// @par Example
/// @code
/// struct Sender {};
/// struct Changed { int value; };
/// Sender sender{};
/// auto manager = saber::events::EventManager::Make();
/// auto registration = manager->Register(saber::UsingRAII{},
///     saber::events::EventCallback([](Sender&, const Changed& event) {
///         (void)event.value;
///     }));
/// manager->Notify(sender, Changed{42});
/// @endcode
class EventManager :
	public std::enable_shared_from_this<EventManager> // is-a: enable_shared_from_this
{
public:
	/// @brief Registration token type used to identify one callback registration.
	/// @details Tokens are generated uniquely and are valid only for the EventManager that created them.
	using Token = EventToken;

	/// @brief Move-only RAII owner of a registration token.
	/// @details Destroying or resetting a valid handler unregisters its callback. The handler must not outlive its
	///          manager if automatic unregistration is required; if the manager has already been destroyed, cleanup
	///          safely does nothing.
	using TokenHandler = raii::ResourceHandler<Token, raii::ResourceDeleter<Token>>;

public:
	/// @brief Creates a manager with the requested dispatch policy.
	/// @param inPolicy `kSingle` dispatches sequentially; `kParallel` may invoke matching callbacks concurrently.
	/// @return A shared pointer to the newly created manager.
	/// @details The default policy is `ThreadingPolicy::kSingle`. Use shared ownership because RAII registration
	///          handlers keep a weak reference to the manager for automatic unregistration.
	static std::shared_ptr<EventManager> Make(ThreadingPolicy inPolicy = ThreadingPolicy::kSingle);

	/// @brief Destroys the manager and releases its registrations.
	/// @details Outstanding TokenHandlers become harmless when destroyed after the manager; they cannot unregister
	///          from a manager that no longer exists.
	virtual ~EventManager() = default;

public:
	/// @brief Registers a copy of a callback and returns an RAII registration handle.
	/// @param inCallback Callback to copy and register; the original remains unchanged and may be reused.
	/// @return Move-only handler that unregisters this registration when reset or destroyed.
	/// @details Each call creates an independent registration, even when passed the same callback. The handler must
	///          not be discarded if the registration should remain active.
	[[nodiscard]] TokenHandler Register(UsingRAII, const EventCallback& inCallback);

	/// @brief Registers a callback by moving it and returns an RAII registration handle.
	/// @param ioCallback Callback whose stored callable is moved into the manager.
	/// @return Move-only handler that unregisters this registration when reset or destroyed.
	/// @details The source callback is consumed. The handler must not be discarded if the registration should remain active.
	[[nodiscard]] TokenHandler Register(UsingRAII, EventCallback&& ioCallback);

	/// @brief Registers a copy of a callback and returns its token.
	/// @param inCallback Callback to copy and register; the original remains unchanged and may be reused.
	/// @return Token identifying this registration; retain it to unregister the callback.
	/// @details Each call creates an independent registration. Unlike the UsingRAII overload, this registration remains
	///          active until Unregister is called or the manager is destroyed.
	[[nodiscard]] Token Register(const EventCallback& inCallback);

	/// @brief Registers a callback by moving it and returns its token.
	/// @param ioCallback Callback whose stored callable is moved into the manager.
	/// @return Token identifying this registration; retain it to unregister the callback.
	/// @details The source callback is consumed. The registration remains active until Unregister is called or the
	///          manager is destroyed.
	[[nodiscard]] Token Register(EventCallback&& ioCallback);

	/// @brief Removes a callback registration from this manager.
	/// @param inToken Token returned by Register for this manager.
	/// @details The token must identify an active registration owned by this manager. Passing a foreign or already
	///          removed token violates the precondition and triggers the library's requirement failure. A callback
	///          already included in an in-progress notification snapshot may still finish dispatching.
	void Unregister(Token inToken);

	/// @brief Dispatches an event to all registered callbacks with the matching sender and event types.
	/// @tparam SenderType Concrete sender type, deduced from `inSender`.
	/// @tparam EventType Concrete event type, deduced from `inEvent`.
	/// @param inSender Mutable reference to the event sender, passed to callbacks as `SenderType&`.
	/// @param inEvent Event data, passed to callbacks as `const EventType&`.
	/// @details Only registrations with the same inferred sender/event type pair are invoked. The callback collection
	///          is snapshotted for dispatch: registration changes during notification are observed by later calls,
	///          while callbacks already in the current snapshot may still run. Under `kParallel`, matching callbacks
	///          may execute concurrently and in unspecified order. Callback exceptions do not propagate to the caller.
	template<typename SenderType, typename EventType>
	void Notify(SenderType& inSender, const EventType& inEvent);

protected:
	EventManager() = default;

	static void Invoke(const EventCallback& inCallback, const std::any& inAnyArgs);

private:
	/// @brief NVI hook that stores a callback and returns its manager-owned registration token.
	/// @param inEventKind Exact sender/event type key obtained from the callback.
	/// @param ioCallback Callback to move into the manager's registration state.
	/// @return A token unique to this registration and owned by this manager.
	/// @details This private pure virtual is the implementation point behind the public Register overloads. Derived
	///          managers must store the callback together with its event-kind key so OnNotify can later find it, and
	///          must ensure OnUnregister can remove the returned token. The base class handles lvalue copying, rvalue
	///          forwarding, and construction of optional RAII handlers before reaching this hook.
	virtual Token OnRegister(std::type_index inEventKind, EventCallback&& ioCallback) = 0;

	/// @brief NVI hook that removes one previously registered callback from manager state.
	/// @param inToken Token returned by this manager's OnRegister implementation.
	/// @details Implementations must reject tokens that are not active registrations belonging to this manager.
	///          A notification already using a snapshot may still hold and invoke the removed callback until that
	///          dispatch completes; new notification snapshots must not include it.
	virtual void OnUnregister(Token inToken) = 0;

	/// @brief NVI hook that dispatches type-erased event arguments to matching registered callbacks.
	/// @param inEventKind Exact sender/event type key corresponding to `inAnyArgs`.
	/// @param inAnyArgs Type-erased tuple containing a sender reference and a const event reference.
	/// @details Implementations compare `inEventKind` with each registration's key and invoke only matches through
	///          EventManager::Invoke. The erased argument value must remain alive and unmodified for all invocations.
	///          In a parallel manager, accesses to registration state must be synchronized, callbacks may run
	///          concurrently, and exceptions must not escape Notify's public boundary.
	virtual void OnNotify(std::type_index inEventKind, std::any&& inAnyArgs) = 0;

}; // class EventManager

#if SABER_PRAGMA(REGION)
#pragma endregion {}
#endif

namespace detail {

// ------------------------------------------------------------------
#if SABER_PRAGMA(REGION)
#pragma region class EventManagerImpl
#endif

class EventManagerImpl final :
	public EventManager // is-a: EventManager
{
public:
	~EventManagerImpl() override = default;

private:
	friend class EventManager; // allow EventManager::Make() to construct EventManagerImpl{}
	EventManagerImpl() = default;
	// Writers call this before changing registrations. A notification snapshot shares the current vector;
	// when that happens, detach the writer onto a copy so the active iteration remains unchanged.
	auto& GetCallbackListOrCopy();

private:
	// --- EventManager(NVI)---
	Token OnRegister(std::type_index inEventKind, EventCallback&& ioCallback) override;
	void OnUnregister(Token inToken) override;
	void OnNotify(std::type_index inEventKind, std::any&& inAnyArgs) override;

private:
	using CallbackList = std::vector<std::tuple<Token, std::type_index, EventCallback>>;
	using CallbackElement = CallbackList::value_type;
	std::shared_ptr<CallbackList> mCallbackList{std::make_shared<CallbackList>()};
}; // class EventManagerImpl

// --- inlines ---

inline auto& EventManagerImpl::GetCallbackListOrCopy()
{
	// This implementation is single-threaded; use_count() is not a synchronization primitive.
	{
		const bool hasActiveSnapshot = (mCallbackList.use_count() > 1);
		if (hasActiveSnapshot)
		{
			// Detach to a copy so the active snapshot remains unchanged
			mCallbackList = std::make_shared<CallbackList>(*mCallbackList);
		}
	}
	return *mCallbackList;
}

inline EventManager::Token
	EventManagerImpl::OnRegister(std::type_index inEventKind, EventCallback&& ioCallback)
{
	// Create a manager-unique identity, then append the owned callback and its routing key to live state.
	Token token = GenerateToken();
	auto& callbackList = GetCallbackListOrCopy();
	callbackList.emplace_back(token, inEventKind, std::move(ioCallback));
	return token;
}

inline void EventManagerImpl::OnUnregister(Token inToken)
{
	// Detach first if a notification is iterating the old list, then locate the unique registration to remove.
	auto& callbackList = GetCallbackListOrCopy();
	auto findToken = [inToken](const CallbackElement& inElement)
	{
		const auto& token = std::get<0>(inElement); // <0> is `Token` from the tuple
		const bool wasFound = (token == inToken);
		return wasFound;
	};

	// There will only ever be one matching token, therefore, we can use std::find_if to
	// find the first matching token and erase it without needing to go through the entire list with std::remove_if
	const auto didFind = std::find_if(callbackList.begin(), callbackList.end(), findToken);

	SABER_REQUIRE(didFind != callbackList.end());

	// Fill the hole with the last element, then pop it. This is O(1) after lookup and intentionally does not preserve order.
	CallbackElement removed = std::move(*didFind); // destroyed at scope exit, after the list is consistent
	*didFind = std::move(callbackList.back());
	callbackList.pop_back();
}

inline void EventManagerImpl::OnNotify(std::type_index inEventKind, std::any&& inAnyArgs)
{
	// Keep the current vector alive for this dispatch. Reentrant mutations will detach to a copy, so this
	// notification sees a fixed registration set even if a callback registers or unregisters callbacks.
	auto snapshot = mCallbackList;
	auto invokeMatchingCallbacks = [&inAnyArgs, &inEventKind](const auto& inElement) -> void
	{
		const auto& [token, kind, callback] = inElement;
		const bool isMatching = (inEventKind == kind);
		if (isMatching)
		{
			// Stop exceptions from propagating to top level with try/catch
			try
			{
				EventManager::Invoke(callback, inAnyArgs); // Reference operator(): invoke the callback
			}
			catch (...)
			{
				// SABER_ASSERT drops you into debugger for debug builds
				// but does nothing for release builds
				SABER_ASSERT(!"Unexpected exception");
			}
		}
	};

	// Visit the stable snapshot. Only matching event kinds are invoked; its shared ownership is released
	// automatically on return, allowing an obsolete pre-mutation vector to be reclaimed.
	std::for_each(snapshot->begin(), snapshot->end(), invokeMatchingCallbacks);
}

#if SABER_PRAGMA(REGION)
#pragma endregion {}
#endif

// ------------------------------------------------------------------
#if SABER_PRAGMA(REGION)
#pragma region class EventManagerParallelImpl
#endif

// Parallel implementation, using RCU (read-copy-update). A published callback list is never modified:
// writers build a replacement list under mMutex and swap it in, while notifiers take a shared snapshot
// under mMutex and then dispatch without holding the lock. Because nothing ever writes to a list a
// notifier can see, no use_count() check or memory fence is needed for correctness.
//
// List elements hold the callback through shared_ptr<const EventCallback>, so building a replacement
// list copies reference counts rather than the callbacks themselves (no std::any copies, no allocations
// per callback). Retired lists, and the callbacks they own, are released after mMutex is unlocked, so a
// callback's destructor may safely call back into this manager.
class EventManagerParallelImpl final :
	public EventManager // is-a: EventManager
{
public:
	~EventManagerParallelImpl() override = default;

private:
	friend class EventManager; // allow EventManager::Make() to construct EventManagerParallelImpl
	EventManagerParallelImpl() = default;

private:
	// --- EventManager(NVI)---
	Token OnRegister(std::type_index inEventKind, EventCallback&& ioCallback) override;
	void OnUnregister(Token inToken) override;
	void OnNotify(std::type_index inEventKind, std::any&& inAnyArgs) override;

private:
	using CallbackPtr = std::shared_ptr<const EventCallback>;
	using CallbackList = std::vector<std::tuple<Token, std::type_index, CallbackPtr>>;
	using CallbackElement = CallbackList::value_type;
	using CallbackListPtr = std::shared_ptr<const CallbackList>;

	// The currently published list. Read and replaced only while holding mMutex; never modified in place.
	CallbackListPtr mCallbackList{std::make_shared<CallbackList>()};
	std::mutex mMutex;
}; // class EventManagerParallelImpl

// --- inlines ---

inline EventManager::Token
	EventManagerParallelImpl::OnRegister(std::type_index inEventKind, EventCallback&& ioCallback)
{
	// Token generation is atomic and the callback allocation needs no lock, so do both before locking.
	const Token token = GenerateToken();
	CallbackPtr callback = std::make_shared<EventCallback>(std::move(ioCallback));

	CallbackListPtr retired;
	{
		std::lock_guard<std::mutex> lock(mMutex);

		// Copy the published list (reference-count bumps only), append, and publish the replacement.
		auto next = std::make_shared<CallbackList>();
		next->reserve(mCallbackList->size() + 1);
		next->insert(next->end(), mCallbackList->begin(), mCallbackList->end());
		next->emplace_back(token, inEventKind, std::move(callback));
		retired = std::exchange(mCallbackList, std::move(next));
	}
	// `retired` is released here, outside the lock. Notifiers still holding it keep it alive.
	return token;
}

inline void EventManagerParallelImpl::OnUnregister(Token inToken)
{
	CallbackListPtr retired;
	{
		std::lock_guard<std::mutex> lock(mMutex);

		const CallbackList& current = *mCallbackList;
		const auto found = std::find_if(current.begin(), current.end(),
			[inToken](const CallbackElement& inElement)
			{
				const auto& token = std::get<0>(inElement); // <0> is `Token` from the tuple
				const bool wasFound = (token == inToken);
				return wasFound;
			});
		SABER_REQUIRE(found != current.end());

		// Copy everything except the removed registration. This preserves registration order.
		auto next = std::make_shared<CallbackList>();
		next->reserve(current.size() - 1);
		next->insert(next->end(), current.begin(), found);
		next->insert(next->end(), std::next(found), current.end());
		retired = std::exchange(mCallbackList, std::move(next));
	}
	// The old list is released here, outside the lock. If no notifier still holds a snapshot that contains it,
	// the removed callback is destroyed now, so its destructor may safely call back into this manager.
}

inline void EventManagerParallelImpl::OnNotify(std::type_index inEventKind, std::any&& inAnyArgs)
{
	CallbackListPtr snapshot;
	{
		// Capture the published list while synchronized, then release the mutex before executing user code.
		std::lock_guard<std::mutex> lock(mMutex);
		snapshot = mCallbackList;
	}

	// The snapshot is immutable. Different matching callbacks may run concurrently, and the same callback may
	// run concurrently across overlapping notifications, so callback state must be safe for concurrent invocation.
	auto invokeMatchingCallbacks = [inEventKind, &inAnyArgs](const CallbackElement& inElement)
	{
		const auto& [token, kind, callback] = inElement;
		const bool isMatching = (inEventKind == kind);
		if (isMatching)
		{
			try {
				EventManager::Invoke(*callback, inAnyArgs);
			}
			catch (...)
			{
				SABER_ASSERT(!"Unexpected exception");
			}
		}
	};
	std::for_each(std::execution::par, snapshot->begin(), snapshot->end(), invokeMatchingCallbacks);
}

#if SABER_PRAGMA(REGION)
#pragma endregion {}
#endif

} // namespace detail

// ------------------------------------------------------------------
#if SABER_PRAGMA(REGION)
#pragma region EventManager inlines
#endif

inline /*static*/ std::shared_ptr<EventManager>
	EventManager::Make(ThreadingPolicy inPolicy)
{
	std::shared_ptr<EventManager> result{};
	switch (inPolicy)
	{
	case ThreadingPolicy::kParallel:
		result.reset(new detail::EventManagerParallelImpl());
		break;
	case ThreadingPolicy::kSingle:
		result.reset(new detail::EventManagerImpl());
		break;
	//default:
		// We don't use default here because there are only 2 enum values, 
		// and we want the compiler to helpfully alert us if someone ever adds a 3rd enum
	} // switch (inPolicy)
	
	SABER_ENSURE(result, "Unknown ThreadingPolicy!");
	return result;
}

inline EventManager::TokenHandler
	EventManager::Register(UsingRAII, const EventCallback& inCallback)
{
	return Register(UsingRAII{}, EventCallback{inCallback});
}

inline EventManager::TokenHandler
	EventManager::Register(UsingRAII, EventCallback&& ioCallback)
{
	// SABER-76: Token is a value and not a pointer, so TokenHandler stores it inline in
	// TokenDeleter::pointer; there is no heap allocation here. TokenDeleter is stateful
	// (it must know which EventManager to Unregister() from), so it is passed explicitly.
	using TokenDeleter = raii::ResourceDeleter<Token>;
	return TokenHandler{Register(std::move(ioCallback)), TokenDeleter{weak_from_this()}}; // RAII handler for the token
}

inline EventManager::Token
	EventManager::Register(const EventCallback& inCallback)
{
	return Register(EventCallback{inCallback});
}

inline EventManager::Token
	EventManager::Register(EventCallback&& ioCallback)
{
	// TRICKY: virtuals are unable to accept template types, so use typeid and std::type_index
	// to allow us to find callbacks of a certain type from the callback list
	const auto kind = ioCallback.GetEventKind();
	return OnRegister(kind, std::move(ioCallback));
}

inline void EventManager::Unregister(Token inToken)
{
	OnUnregister(inToken);
}

template<typename SenderType, typename EventType>
inline void EventManager::Notify(SenderType& inSender, const EventType& inEvent)
{
	// Sender of an event cannot be const
	static_assert(!std::is_const_v<SenderType>, "Notify requires a non-const sender");
	using ArgsTraits = detail::EventArgsTraits<SenderType&, const EventType&>;
	using ArgsType = typename ArgsTraits::ValueType;

	const auto kEventKind = ArgsTraits::kTypeIndex;
	ArgsType args{inSender, inEvent};
	OnNotify(kEventKind, std::any{args}); // Explicit copy
}

inline /*static*/ void EventManager::Invoke(const EventCallback& inCallback, const std::any& inAnyArgs)
{
	inCallback(inAnyArgs);
}

#if SABER_PRAGMA(REGION)
#pragma endregion {}
#endif

} // namespace saber::events

namespace saber::raii {

inline void ResourceDeleter<events::EventToken>::operator()(events::EventToken& inEventToken) const noexcept
{
	do
	{
		// Check whether the token exists and is not the null sentinel value 0
		if (!inEventToken)
		{
			break;
		}

		auto eventManager = mWeakManager.lock();
		if (!eventManager)
		{
			break;
		}

		try 
		{
			eventManager->Unregister(inEventToken); // OK now — EventManager is complete
		}
		catch (...)
		{
			SABER_ASSERT(!"Token Unregister Failed!");
		}
		
	} while (false);
}

} // namespace saber::raii

#endif // SABER_EVENTS_EVENTMANAGER_HPP
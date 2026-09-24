#include "metamod_khook.h"

#include <atomic>
#include <cassert>
#include <condition_variable>
#include <mutex>

#if defined(__GNUC__)
#define KHOOK_CALLBACK __attribute__((no_sanitize("address", "undefined")))
// SafetyHook temporarily changes the target page protection while patching it.
// Keep the test target off the executable's PLT page so its libc calls remain executable.
__attribute__((noinline, aligned(4096))) KHOOK_CALLBACK
#else
#define KHOOK_CALLBACK
#endif
static int TargetFunction(int left, int right)
{
	return left + right;
}

class TargetClass {
public:
	virtual int TargetMethod(int value)
	{
		return value + 1;
	}
};

#if defined(__GNUC__)
__attribute__((aligned(4096)))
#endif
static KHOOK_CALLBACK int FunctionPre(int, int)
{
	KHook::SaveReturnValue(KHook::Action::Ignore, nullptr, 0, nullptr, nullptr, false);
	return 0;
}

static KHOOK_CALLBACK int FunctionOriginal(int left, int right)
{
	auto original = reinterpret_cast<int (*)(int, int)>(KHook::GetOriginalFunction());
	auto result = original(left, right);
	KHook::SaveReturnValue(
		KHook::Action::Ignore,
		&result,
		sizeof(result),
		reinterpret_cast<void*>(KHook::init_operator<int>),
		reinterpret_cast<void*>(KHook::deinit_operator<int>),
		true
	);
	return result;
}

static KHOOK_CALLBACK int FunctionReturn(int, int)
{
	auto result = *static_cast<int*>(KHook::GetCurrentValuePtr(true));
	KHook::DestroyReturnValue();
	return result;
}

static KHOOK_CALLBACK int VirtualPre(TargetClass*, int)
{
	KHook::SaveReturnValue(KHook::Action::Ignore, nullptr, 0, nullptr, nullptr, false);
	return 0;
}

static KHOOK_CALLBACK int VirtualOriginal(TargetClass* target, int value)
{
	auto original = KHook::BuildMFP<int (TargetClass::*)(int)>(KHook::GetOriginalFunction());
	auto result = (target->*original)(value);
	KHook::SaveReturnValue(
		KHook::Action::Ignore,
		&result,
		sizeof(result),
		reinterpret_cast<void*>(KHook::init_operator<int>),
		reinterpret_cast<void*>(KHook::deinit_operator<int>),
		true
	);
	return result;
}

static KHOOK_CALLBACK int VirtualReturn(TargetClass*, int)
{
	auto result = *static_cast<int*>(KHook::GetCurrentValuePtr(true));
	KHook::DestroyReturnValue();
	return result;
}

static KHOOK_CALLBACK void HookRemoved(KHook::HookID_t)
{
}

static void CountRemoval(KHook::HookID_t, void* context)
{
	static_cast<std::atomic<unsigned int>*>(context)->fetch_add(1);
}

struct ReentrantRemoval {
	KHookImpl* hooks;
	std::atomic<unsigned int>* count;
};

static void RemoveAgain(KHook::HookID_t id, void* raw_context)
{
	auto context = static_cast<ReentrantRemoval*>(raw_context);
	context->count->fetch_add(1);
	context->hooks->RemoveHook(id, false);
}

struct EmptySignal {
	std::mutex mutex;
	std::condition_variable condition;
	unsigned int count = 0;
};

static void CountEmpty(void* raw_context)
{
	auto context = static_cast<EmptySignal*>(raw_context);
	{
		std::lock_guard guard(context->mutex);
		++context->count;
	}
	context->condition.notify_all();
}

static void WaitForEmpty(EmptySignal& signal)
{
	std::unique_lock lock(signal.mutex);
	signal.condition.wait(lock, [&signal] { return signal.count != 0; });
}

int main()
{
	KHookImpl hooks;
	std::atomic<unsigned int> removals{0};
	ReentrantRemoval reentrant{&hooks, &removals};
	EmptySignal empty;

	auto function_id = hooks.SetupHook(
		reinterpret_cast<void*>(&TargetFunction),
		nullptr,
		reinterpret_cast<void*>(&HookRemoved),
		reinterpret_cast<void*>(&FunctionPre),
		nullptr,
		reinterpret_cast<void*>(&FunctionReturn),
		reinterpret_cast<void*>(&FunctionOriginal),
		2 * sizeof(void*),
		false
	);
	assert(function_id != KHook::INVALID_HOOK);
	assert(hooks.m_hooks->Size() == 1);
	assert(TargetFunction(20, 22) == 42);
	hooks.RemoveHook(function_id, false, &RemoveAgain, &reentrant);
	assert(hooks.m_hooks->Size() == 0);
	assert(removals.load() == 1);

	TargetClass target;
	auto vtable = *reinterpret_cast<void***>(&target);
	auto index = KHook::GetVtableIndex(&TargetClass::TargetMethod);
	auto virtual_id = hooks.SetupVirtualHook(
		vtable,
		index,
		nullptr,
		reinterpret_cast<void*>(&HookRemoved),
		reinterpret_cast<void*>(&VirtualPre),
		nullptr,
		reinterpret_cast<void*>(&VirtualReturn),
		reinterpret_cast<void*>(&VirtualOriginal),
		2 * sizeof(void*),
		false
	);
	assert(virtual_id != KHook::INVALID_HOOK);
	assert(hooks.m_hooks->Size() == 1);
	assert(target.TargetMethod(41) == 42);
	hooks.RemoveHook(virtual_id, true, &CountRemoval, &removals);
	auto pending = hooks.m_hooks->BeginUnload(&CountEmpty, &empty);
	assert(pending.empty());
	hooks.m_hooks->ArmUnload();
	// A synchronous duplicate must join the pending removal instead of
	// registering a second KHook removal callback that can never run.
	hooks.RemoveHook(virtual_id, false, &CountRemoval, &removals);
	WaitForEmpty(empty);
	assert(hooks.m_hooks->Size() == 0);
	assert(removals.load() == 3);
	assert(empty.count == 1);

	auto empty_tracker = std::make_shared<KHookTracker>();
	EmptySignal initially_empty;
	assert(empty_tracker->BeginUnload(&CountEmpty, &initially_empty).empty());
	assert(initially_empty.count == 0);
	empty_tracker->ArmUnload();
	assert(initially_empty.count == 1);

	KHook::Shutdown();
	return 0;
}

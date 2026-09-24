/**
 * vim: set ts=4 sw=4 tw=99 noet :
 * ======================================================
 * Metamod:Source
 * Copyright (C) 2026 AlliedModders LLC and authors.
 * All rights reserved.
 * ======================================================
 *
 * This software is provided 'as-is', without any express or implied warranty.
 * In no event will the authors be held liable for any damages arising from
 * the use of this software.
 *
 * Permission is granted to anyone to use this software for any purpose,
 * including commercial applications, and to alter it and redistribute it
 * freely, subject to the following restrictions:
 *
 * 1. The origin of this software must not be misrepresented; you must not
 * claim that you wrote the original software. If you use this software in a
 * product, an acknowledgment in the product documentation would be
 * appreciated but is not required.
 * 2. Altered source versions must be plainly marked as such, and must not be
 * misrepresented as being the original software.
 * 3. This notice may not be removed or altered from any source distribution.
 *
 * Version: $Id$
 */

#include "metamod_khook.h"

namespace {

thread_local KHookTracker* g_completing_tracker = nullptr;
thread_local KHook::HookID_t g_completing_id = KHook::INVALID_HOOK;

struct CompletionScope {
	CompletionScope(KHookTracker* tracker, KHook::HookID_t id)
	 : previous_tracker(g_completing_tracker), previous_id(g_completing_id)
	{
		g_completing_tracker = tracker;
		g_completing_id = id;
	}

	~CompletionScope()
	{
		g_completing_tracker = previous_tracker;
		g_completing_id = previous_id;
	}

	KHookTracker* previous_tracker;
	KHook::HookID_t previous_id;
};

struct RemovalContext {
	explicit RemovalContext(std::shared_ptr<KHookTracker> tracker)
	 : tracker(std::move(tracker))
	{
	}

	std::shared_ptr<KHookTracker> tracker;
};

} // namespace

void KHookTracker::Register(KHook::HookID_t id)
{
	std::lock_guard guard(m_mutex);
	m_hooks.insert(id);
}

KHookTracker::RemovalState KHookTracker::BeginRemoval(KHook::HookID_t id, RemovalFn removal_fn, void* context)
{
	std::lock_guard guard(m_mutex);
	if (m_hooks.find(id) == m_hooks.end())
		return RemovalState::NotOwned;

	if (removal_fn)
		m_callbacks[id].push_back({removal_fn, context});

	if (!m_pending.insert(id).second) {
		if (g_completing_tracker == this && g_completing_id == id)
			return RemovalState::Reentrant;
		return RemovalState::Pending;
	}

	return RemovalState::Start;
}

void KHookTracker::WaitForRemoval(KHook::HookID_t id)
{
	std::unique_lock lock(m_mutex);
	m_removed.wait(lock, [this, id] { return m_hooks.find(id) == m_hooks.end(); });
}

void KHookTracker::CompleteRemoval(KHook::HookID_t id)
{
	CompletionScope completion(this, id);
	for (;;) {
		std::vector<RemovalCallback> callbacks;
		{
			std::lock_guard guard(m_mutex);
			auto iter = m_callbacks.find(id);
			if (iter != m_callbacks.end())
				callbacks.swap(iter->second);
		}

		for (const auto& callback : callbacks)
			callback.fn(id, callback.context);

		EmptyFn empty_fn = nullptr;
		void* empty_context = nullptr;
		{
			std::lock_guard guard(m_mutex);
			auto iter = m_callbacks.find(id);
			if (iter != m_callbacks.end() && !iter->second.empty())
				continue;

			m_callbacks.erase(id);
			m_pending.erase(id);
			m_hooks.erase(id);
			m_removed.notify_all();
			if (m_unload_armed && m_hooks.empty()) {
				empty_fn = m_empty_fn;
				empty_context = m_empty_context;
				m_empty_fn = nullptr;
				m_empty_context = nullptr;
			}
		}

		if (empty_fn)
			empty_fn(empty_context);
		return;
	}
}

std::vector<KHook::HookID_t> KHookTracker::BeginUnload(EmptyFn empty_fn, void* context)
{
	std::lock_guard guard(m_mutex);
	m_empty_fn = empty_fn;
	m_empty_context = context;

	std::vector<KHook::HookID_t> hooks;
	for (auto id : m_hooks) {
		if (m_pending.insert(id).second)
			hooks.push_back(id);
	}
	return hooks;
}

void KHookTracker::ArmUnload()
{
	EmptyFn empty_fn = nullptr;
	void* empty_context = nullptr;
	{
		std::lock_guard guard(m_mutex);
		m_unload_armed = true;
		if (m_hooks.empty()) {
			empty_fn = m_empty_fn;
			empty_context = m_empty_context;
			m_empty_fn = nullptr;
			m_empty_context = nullptr;
		}
	}

	if (empty_fn)
		empty_fn(empty_context);
}

size_t KHookTracker::Size()
{
	std::lock_guard guard(m_mutex);
	return m_hooks.size();
}

KHookImpl::KHookImpl()
 : m_hooks(std::make_shared<KHookTracker>())
{
}

KHook::HookID_t KHookImpl::SetupHook(
	void* function,
	void* context,
	void* removed_function,
	void* pre,
	void* post,
	void* make_return,
	void* make_call_original,
	unsigned int stack_size,
	bool async
)
{
	auto id = KHook::SetupHook(
		function,
		context,
		removed_function,
		pre,
		post,
		make_return,
		make_call_original,
		stack_size,
		async
	);
	if (id != KHook::INVALID_HOOK)
		m_hooks->Register(id);
	return id;
}

KHook::HookID_t KHookImpl::SetupVirtualHook(
	void** vtable,
	int index,
	void* context,
	void* removed_function,
	void* pre,
	void* post,
	void* make_return,
	void* make_call_original,
	unsigned int stack_size,
	bool async
)
{
	auto id = KHook::SetupVirtualHook(
		vtable,
		index,
		context,
		removed_function,
		pre,
		post,
		make_return,
		make_call_original,
		stack_size,
		async
	);
	if (id != KHook::INVALID_HOOK)
		m_hooks->Register(id);
	return id;
}

void KHookImpl::RemoveHook(KHook::HookID_t id, bool async, void (*hook_removal_fn)(KHook::HookID_t, void*), void* context)
{
	auto state = m_hooks->BeginRemoval(id, hook_removal_fn, context);
	if (state == KHookTracker::RemovalState::NotOwned) {
		KHook::RemoveHook(id, async, hook_removal_fn, context);
		return;
	}
	if (state == KHookTracker::RemovalState::Pending) {
		if (!async)
			m_hooks->WaitForRemoval(id);
		return;
	}
	if (state == KHookTracker::RemovalState::Reentrant)
		return;

	RemoveTracked(id, async, m_hooks);
}

void KHookImpl::RemoveTracked(KHook::HookID_t id, bool async, const std::shared_ptr<KHookTracker>& tracker)
{
	auto removal = new RemovalContext(tracker);
	KHook::RemoveHook(id, async, &KHookImpl::CompleteRemoval, removal);
}

void KHookImpl::CompleteRemoval(KHook::HookID_t id, void* context)
{
	std::unique_ptr<RemovalContext> removal(static_cast<RemovalContext*>(context));
	removal->tracker->CompleteRemoval(id);
}

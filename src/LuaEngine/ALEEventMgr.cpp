/*
* Copyright (C) 2010 - 2025 Eluna Lua Engine <https://elunaluaengine.github.io/>
* This program is free software licensed under GPL version 3
* Please see the included DOCS/LICENSE.md for more information
*/

#include "ALEEventMgr.h"
#include "LuaEngine.h"
#include "Object.h"

extern "C"
{
#include "lua.h"
#include "lauxlib.h"
};

ALEEventProcessor::ALEEventProcessor(ALE** _E, WorldObject* _obj) : m_time(0), hasEvents(false), obj(_obj), E(_E)
{
    // can be called from multiple threads
    // Enforce strict lock order: LOCK_ALE -> eventMgr->GetLock(), and guard against concurrent Uninitialize().
    if (obj)
    {
        LOCK_ALE;
        if (ALE::IsInitialized() && (*E) && (*E)->eventMgr)
        {
            EventMgr::Guard guard((*E)->eventMgr->GetLock());
            (*E)->eventMgr->processors.insert(this);
        }
    }
}

ALEEventProcessor::~ALEEventProcessor()
{
    // can be called from multiple threads
    // Enforce strict lock order: LOCK_ALE -> eventMgr->GetLock().
    // Unregister from EventMgr before tearing down event containers so no
    // concurrent EventMgr::SetState/SetStates can access this processor.
    LOCK_ALE;
    if (obj && ALE::IsInitialized() && (*E) && (*E)->eventMgr)
    {
        EventMgr::Guard guard((*E)->eventMgr->GetLock());
        (*E)->eventMgr->processors.erase(this);
    }
    RemoveEvents_internal();
}

void ALEEventProcessor::Update(uint32 diff)
{
    // Lock-free fast path for objects with no queued Lua timed events.
    // Avoids global LOCK_ALE contention across MapUpdater worker threads.
    // Use atomic fetch_add so m_time can never lose increments or rewind.
    if (!hasEvents.load(std::memory_order_acquire))
    {
        m_time.fetch_add(diff, std::memory_order_relaxed);
        return;
    }

    // Serialize eventList/eventMap mutations and luaL_unref against other MapUpdater / Lua threads.
    // LOCK_ALE is a std::recursive_mutex so re-entering it inside OnTimedEvent is safe.
    LOCK_ALE;
    uint64 now = m_time.fetch_add(diff, std::memory_order_relaxed) + diff;

    if (!ALE::IsInitialized() || !(*E) || !(*E)->HasLuaState())
    {
        RemoveEvents_internal();
        return;
    }

    for (EventList::iterator it = eventList.begin(); it != eventList.end() && it->first <= now; it = eventList.begin())
    {
        LuaEvent* luaEvent = it->second;
        eventList.erase(it);

        if (luaEvent->state != LUAEVENT_STATE_ERASE)
            eventMap.erase(luaEvent->funcRef);

        if (luaEvent->state == LUAEVENT_STATE_RUN)
        {
            uint32 delay = luaEvent->delay;
            bool remove = luaEvent->repeats == 1;
            if (!remove)
                AddEvent(luaEvent); // Reschedule before calling incase RemoveEvents used

            // Call the timed event
            (*E)->OnTimedEvent(luaEvent->funcRef, delay, luaEvent->repeats ? luaEvent->repeats-- : luaEvent->repeats, obj);

            if (!remove)
                continue;
        }

        // Event should be deleted (executed last time or set to be aborted)
        RemoveEvent(luaEvent);
    }

    if (eventList.empty())
        hasEvents.store(false, std::memory_order_release);
}

void ALEEventProcessor::SetStates(LuaEventState state)
{
    for (EventList::iterator it = eventList.begin(); it != eventList.end(); ++it)
        it->second->SetState(state);
    if (state == LUAEVENT_STATE_ERASE)
        eventMap.clear();
}

void ALEEventProcessor::RemoveEvents_internal()
{
    //if (!final)
    //{
    //    for (EventList::iterator it = eventList.begin(); it != eventList.end(); ++it)
    //        it->second->to_Abort = true;
    //    return;
    //}

    for (EventList::iterator it = eventList.begin(); it != eventList.end(); ++it)
        RemoveEvent(it->second);

    eventList.clear();
    eventMap.clear();
    hasEvents.store(false, std::memory_order_release);
}

void ALEEventProcessor::SetState(int eventId, LuaEventState state)
{
    auto it = eventMap.find(eventId);
    if (it != eventMap.end())
        it->second->SetState(state);
    if (state == LUAEVENT_STATE_ERASE)
        eventMap.erase(eventId);
}

void ALEEventProcessor::AddEvent(LuaEvent* luaEvent)
{
    luaEvent->GenerateDelay();
    eventList.insert(std::pair<uint64, LuaEvent*>(m_time.load(std::memory_order_relaxed) + luaEvent->delay, luaEvent));
    eventMap[luaEvent->funcRef] = luaEvent;
    hasEvents.store(true, std::memory_order_release);
}

void ALEEventProcessor::AddEvent(int funcRef, uint32 min, uint32 max, uint32 repeats)
{
    AddEvent(new LuaEvent(funcRef, min, max, repeats));
}

void ALEEventProcessor::RemoveEvent(LuaEvent* luaEvent)
{
    // Unreference if should and if ALE was not yet uninitialized and if the lua state still exists
    if (luaEvent->state != LUAEVENT_STATE_ERASE && ALE::IsInitialized() && (*E) && (*E)->HasLuaState())
    {
        // Free lua function ref
        luaL_unref((*E)->L, LUA_REGISTRYINDEX, luaEvent->funcRef);
    }
    delete luaEvent;
}

EventMgr::EventMgr(ALE** _E) : globalProcessor(new ALEEventProcessor(_E, NULL)), E(_E)
{
}

EventMgr::~EventMgr()
{
    LOCK_ALE;
    {
        Guard guard(GetLock());
        if (!processors.empty())
            for (ProcessorSet::const_iterator it = processors.begin(); it != processors.end(); ++it) // loop processors
                (*it)->RemoveEvents_internal();
        globalProcessor->RemoveEvents_internal();
    }
    delete globalProcessor;
    globalProcessor = NULL;
}

void EventMgr::SetStates(LuaEventState state)
{
    LOCK_ALE;
    Guard guard(GetLock());
    if (!processors.empty())
        for (ProcessorSet::const_iterator it = processors.begin(); it != processors.end(); ++it) // loop processors
            (*it)->SetStates(state);
    globalProcessor->SetStates(state);
}

void EventMgr::SetState(int eventId, LuaEventState state)
{
    LOCK_ALE;
    Guard guard(GetLock());
    if (!processors.empty())
        for (ProcessorSet::const_iterator it = processors.begin(); it != processors.end(); ++it) // loop processors
            (*it)->SetState(eventId, state);
    globalProcessor->SetState(eventId, state);
}

#pragma once

#include "GameTaskDefs.h"
#include "object_interfaces.h"

class CGameTaskWrapper;
class CGameTask;
class CMapLocation;

class CGameTaskManager
{
	CGameTaskWrapper* m_gametasks_wrapper;
	vGameTasks* m_gametasks;

	enum { eChanged = (1 << 0), };

	Flags8 m_flags;
	u32 m_actual_frame;
	u16 m_owner; // mp: entity id of the player this manager belongs to (0 = the ghost/default actor, the only one in single player)
	shared_str m_active_id; // mp: active task of a non-default owner (the default owner keeps the global g_active_task_id: it is saved/loaded)
	const shared_str& ActiveId() const;
protected:
	void UpdateActiveTask();
public:

	explicit CGameTaskManager(u16 owner = 0);
	u16 Owner() const { return m_owner; }
	void Rekey(u16 new_owner); // mp: the owner respawned as a new entity; its task data was moved in the registry container
	~CGameTaskManager();

	vGameTasks& GetGameTasks();
	CGameTask* HasGameTask(const CMapLocation* ml, bool only_inprocess);
	CGameTask* HasGameTask(const shared_str& id, bool only_inprocess);
	CGameTask* GiveGameTaskToActor(CGameTask* t, u32 timeToComplete, bool bCheckExisting, u32 timer_ttl);
	void SetTaskState(const shared_str& id, ETaskState state);
	void SetTaskState(CGameTask* t, ETaskState state);

	void RPC_UpdateTaskName();

	void __stdcall UpdateTasks();

	CGameTask* ActiveTask();
	//	void					SetActiveTask					(const shared_str& id);
	void SetActiveTask(CGameTask* task);
	u32 ActualFrame() const { return m_actual_frame; }

	CGameTask* IterateGet(CGameTask* t, ETaskState state, bool bForward);
	u32 GetTaskIndex(CGameTask* t, ETaskState state);
	u32 GetTaskCount(ETaskState state);
	void MapLocationRelcase(CMapLocation* ml);

	void ResetStorage() { m_gametasks = NULL; };
	void DumpTasks();
};

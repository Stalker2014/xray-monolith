#pragma once
#include "actor_statistic_defs.h"

class CActorStatisticsWrapper;

class CActorStatisticMgr
{
private:
	CActorStatisticsWrapper* m_actor_stats_wrapper;
	vStatSectionData& GetStorage();
public:
	explicit CActorStatisticMgr(u16 owner = 0); // mp: entity id of the owning actor (was hardcoded 0)
	~CActorStatisticMgr();
	SStatSectionData& GetSection(const shared_str& key);

	void AddPoints(const shared_str& key, const shared_str& detail_key, const shared_str& str_value);
	void AddPoints(const shared_str& key, const shared_str& detail_key, s32 cnt, s32 pts);
	s32 GetSectionPoints(const shared_str& key);
	const vStatSectionData& GetCStorage();
};

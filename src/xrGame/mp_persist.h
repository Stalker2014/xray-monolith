#pragma once
// mp (server only): persistence of the level worker (mp_persist_sv.cpp, docs/research/phase4-design.md). Main thread only.
#include "../xrEngine/igame_persistent.h"
class CALifeSimulator;
class CALifeObjectRegistry;

void mp_persist_boot(IGame_Persistent::params& p);  // first simulator: open the database, resume
void mp_persist_place(CALifeObjectRegistry& objects); // during a load: the ghost actor on the level of -mp_level
void mp_persist_loaded(CALifeSimulator* sim);
int mp_persist_attach(u32 pid, const char* key, u16& eid, Fvector& pos, float& health); // 0 no avatar, 1 attached, 2 ask again next tick
void mp_persist_created(u32 pid, const char* key, u16 eid);
void mp_persist_rekey(u16 old_id, u16 new_id);
bool mp_persist_detach(u32 pid);                    // true: the avatar is kept
void mp_persist_request();                          // console mp_save
void mp_persist_frame();
void mp_persist_export(const char* args);           // console mp_export <key> <file> [remove]: the character of a player who is away, into a file
void mp_persist_import(const char* args);           // console mp_import <key> <file>: from the file into this world, at the ghost actor's place
bool mp_persist_saving();                          // a requested snapshot is not in the file yet
u32 mp_persist_commits();                          // since the start; does not grow with a snapshot that failed

// the orchestrator of all level workers (mp_orch_sv.cpp)
void mp_orch_frame();

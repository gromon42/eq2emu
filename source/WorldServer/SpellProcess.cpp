/*  
    EQ2Emulator:  Everquest II Server Emulator
    Copyright (C) 2005 - 2026  EQ2EMulator Development Team (http://www.eq2emu.com formerly http://www.eq2emulator.net)

    This file is part of EQ2Emulator.

    EQ2Emulator is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    EQ2Emulator is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with EQ2Emulator.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "SpellProcess.h"
#include "../common/Log.h"
#include "Tradeskills/Tradeskills.h"
#include "ClientPacketFunctions.h"
#include "Rules/Rules.h"
#include "races.h"
#include "WorldDatabase.h"

#include <chrono>
#include <map>

namespace {
	// how long a removed cast or recast timer stays allocated: longer than one pass of SpellProcess::Process
	const int32 TIMER_FREE_DELAY_MS = 1000;

	// a player flagged as casting with no cast timer gets the flag reset after this long (ms)
	const int32 CASTING_RESET_MS = 2000;

	std::mutex casting_without_timer_mutex;
	std::map<Entity*, int32> casting_without_timer;

	// players in the ability recovery that follows a completed cast (SpellProcess::StartRecovery): when it ends,
	// as Timer::GetCurrentTime2. Only compared by address, never dereferenced.
	std::mutex recovering_until_mutex;
	std::map<Entity*, int32> recovering_until;

	// refused or queued casts logged per player (LogCastRefusal): a bot or a key held down cannot flood the log
	const int32 CAST_LOG_WINDOW_MS = 10000;
	const int32 CAST_LOG_MAX_LINES = 5;
	// entries of players idle this long are dropped once the map grows past CAST_LOG_PRUNE_SIZE
	const int32 CAST_LOG_IDLE_MS = 60000;
	const size_t CAST_LOG_PRUNE_SIZE = 256;

	struct CastLogWindow {
		int32 start = 0;
		int32 lines = 0;
		int32 left_out = 0;
	};

	std::mutex cast_log_mutex;
	std::map<int32, CastLogWindow> cast_log_windows; // by character id

	// players' reuse timers, kept across zoning, camp and relog (SpellProcess::RecordRecast / RestoreRecasts).
	// A zone's recast_timers die with the Player object that leaves it; this outlives both.
	struct SavedRecast {
		sint64 expires_at_ms;	// epoch ms
		int32 total_ms;
	};

	std::mutex saved_recasts_mutex;
	std::map<int32, std::map<int32, SavedRecast>> saved_recasts; // character id -> spell id
	std::set<int32> saved_recasts_loaded; // characters whose DB rows were read since the world started

	// reuses at least this long are also saved in the DB, to outlast a world restart
	const int32 SAVED_RECAST_DB_MIN_MS = 10000;

	sint64 EpochMs() {
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	}
}

extern MasterSpellList master_spell_list;
extern WorldDatabase database;
extern MasterSkillList master_skill_list;
extern ConfigReader configReader;
extern LuaInterface* lua_interface;
extern Commands commands;
extern World world;
extern RuleManager rule_manager;
extern Races races;

// True when target (or the owner of a target pet) is in the caster's group or in another group of the caster's raid.
// Takes the group manager's read lock: never call it while holding GroupLock.
static bool IsInCasterGroupOrRaid(Spawn* caster, Spawn* target) {
	if (!caster || !target || !caster->IsEntity() || !target->IsEntity())
		return false;

	Entity* member = (Entity*)target;
	if (member->IsPet() && member->GetOwner())
		member = member->GetOwner();

	GroupMemberInfo* caster_gmi = ((Entity*)caster)->GetGroupMemberInfo();
	GroupMemberInfo* target_gmi = member->GetGroupMemberInfo();
	if (!caster_gmi || !target_gmi)
		return false;

	int32 caster_group_id = caster_gmi->group_id;
	int32 target_group_id = target_gmi->group_id;
	if (caster_group_id == target_group_id)
		return true;

	return world.GetGroupManager()->IsInRaidGroup(caster_group_id, target_group_id);
}

SpellProcess::SpellProcess(){
	last_checked_time = 0;
	MRemoveTargetList.SetName("SpellProcess::MRemoveTargetList");
	MSoloHO.SetName("SpellProcess::m_soloHO");
	MGroupHO.SetName("SpellProcess:m_groupHO");
	MSpellCancelList.SetName("SpellProcess::SpellCancelList");
}

SpellProcess::~SpellProcess(){
	
}

void SpellProcess::RemoveCaster(Spawn* caster, bool lock_spell_process){
	if(lock_spell_process)
		MSpellProcess.lock();
	MutexList<LuaSpell*>::iterator active_spells_itr = active_spells.begin();
	while(active_spells_itr.Next()){
		LuaSpell* spell = active_spells_itr->value;
		if(spell->caster == caster) {
			spell->caster = nullptr;
		}
		if(spell->initial_target == caster->GetID())
			spell->initial_target = 0;
	}
	if(lock_spell_process)
		MSpellProcess.unlock();
}

void SpellProcess::RemoveAllSpells(bool reload_spells){
	ClearSpellScriptTimerList();

	if(reload_spells) {
		active_spells.clear();
	}
	MutexList<LuaSpell*>::iterator active_spells_itr = active_spells.begin();
	while(active_spells_itr.Next()){
		DeleteCasterSpell(active_spells_itr->value, "", true, 0, !reload_spells);
	}

	MSpellProcess.lock();
	
	if(!reload_spells) {
		active_spells_itr = active_spells.begin();
		while(active_spells_itr.Next()){
			active_spells.Remove(active_spells_itr->value);
		}
		active_spells.clear();
	}

	InterruptStruct* interrupt = 0;
	MutexList<InterruptStruct*>::iterator interrupt_list_itr = interrupt_list.begin();
	while(interrupt_list_itr.Next()){
		interrupt = interrupt_list_itr->value;
		CheckInterrupt(interrupt);
		interrupt_list.Remove(interrupt_list_itr->value, true);		
	}
	interrupt_list.clear();

	MutexList<CastTimer*>::iterator cast_timers_itr = cast_timers.begin();	
	while(cast_timers_itr.Next()){
		safe_delete(cast_timers_itr->value->timer);
		cast_timers.Remove(cast_timers_itr->value, true);
	}
	cast_timers.clear();

	MutexList<RecastTimer*>::iterator recast_timers_itr = recast_timers.begin();
	while(recast_timers_itr.Next()){
		recast_timers.Remove(recast_timers_itr->value, true);
	}

	map<LuaSpell*, vector<int32>*>::iterator remove_itr;
	MRemoveTargetList.writelock(__FUNCTION__, __LINE__);
	for (remove_itr = remove_target_list.begin(); remove_itr != remove_target_list.end(); remove_itr++){
		safe_delete(remove_itr->second);
	}
	remove_target_list.clear();
	MRemoveTargetList.releasewritelock(__FUNCTION__, __LINE__);

	map<Client*, HeroicOP*>::iterator solo_ho_itr;
	MSoloHO.writelock(__FUNCTION__, __LINE__);
	for (solo_ho_itr = m_soloHO.begin(); solo_ho_itr != m_soloHO.end(); solo_ho_itr++)
		safe_delete(solo_ho_itr->second);
	m_soloHO.clear();
	MSoloHO.releasewritelock(__FUNCTION__, __LINE__);

	map<int32, HeroicOP*>::iterator group_ho_itr;
	MGroupHO.writelock(__FUNCTION__, __LINE__);
	for (group_ho_itr = m_groupHO.begin(); group_ho_itr != m_groupHO.end(); group_ho_itr++)
		safe_delete(group_ho_itr->second);
	m_groupHO.clear();
	MGroupHO.releasewritelock(__FUNCTION__, __LINE__);

	recast_timers.clear();
	spell_que.clear();
	
	MSpellCancelList.writelock(__FUNCTION__, __LINE__);
	SpellCancelList.clear();
	MSpellCancelList.releasewritelock(__FUNCTION__, __LINE__);
	
	MSpellProcess.unlock();
}

void SpellProcess::Process(){
	if(last_checked_time > Timer::GetCurrentTime2())
		return;
	last_checked_time = Timer::GetCurrentTime2() + 50;
	MSpellProcess.lock_shared();
	CheckSpellScriptTimers();
	if(active_spells.size(true) > 0){		
		LuaSpell* spell = 0;
		MutexList<LuaSpell*>::iterator itr = active_spells.begin();
		map<LuaSpell*, vector<Spawn*> >::iterator remove_itr;
		vector<Spawn*>::iterator target_itr;
		vector<Spawn*>::iterator remove_target_itr;
		while(itr.Next()){
			spell = itr->value;
			ChargeUpkeep(spell);
			if (!spell->spell->GetSpellData()->duration_until_cancel && spell->timer.Check()){
				spell->num_calls++;
				int64 tick_ms = (int64)spell->spell->GetSpellData()->call_frequency * 100;
				int64 duration_ms = (int64)spell->spell->GetSpellData()->duration1 * 100;
				// past the last tick the timer was set to the end time (below): this is the expiry, with no extra tick
				if (tick_ms > 0 && spell->end_time > 0 && tick_ms * (spell->num_calls - 1) > duration_ms) {
					DeleteCasterSpell(spell, "expired");
				}
				// ProcessSpell(spell, flase) will atempt to call the tick() function in the lua script
				// if there is no tick function it will return false, this will cause the server to crash in the event
				// of a spell that has a duration but is not a "until canceled" spell or a spell with a tick (tradeskill buffs)
				// to counter this check to see if the spell has a call_frequency > 0 before we call ProcessSpell()
				else if (tick_ms > 0 && !ProcessSpell(spell, false)) {
					DeleteCasterSpell(spell, "expired");
				}
				// num_calls starts at 1 after cast(), so tick * num_calls is the time of the next tick: once it would fall
				// past the duration (the tick that lands exactly on it is kept: 24 s at 4 s gives 6 ticks), the spell
				// runs on to its end time and expires there, so 4 s at 3 s ticks lasts 4 s, not 3 s
				else if (tick_ms == 0 || tick_ms * spell->num_calls > duration_ms) {
					// signed difference: the ms clock is a 32-bit value that wraps
					sint32 left = (sint32)(spell->end_time - Timer::GetCurrentTime2());
					if (tick_ms > 0 && spell->end_time > 0 && left > 0)
						spell->timer.Start((int32)left);
					else
						DeleteCasterSpell(spell, "expired");
				}
			}
			else
				CheckRemoveTargetFromSpell(spell);
		}
	}
	if (SpellCancelList.size() > 0){
		std::vector<LuaSpell*> tmpList;
		MSpellCancelList.writelock(__FUNCTION__, __LINE__);
		vector<LuaSpell*>::iterator itr = SpellCancelList.begin();
		while (itr != SpellCancelList.end()){
			tmpList.push_back(*itr);
			itr++;
		}
		SpellCancelList.clear();
		MSpellCancelList.releasewritelock(__FUNCTION__, __LINE__);

		itr = tmpList.begin();
		while (itr != tmpList.end()) {
			DeleteCasterSpell(*itr, "canceled");
			itr++;
		}
	}
	if(interrupt_list.size(true) > 0){		
		InterruptStruct* interrupt = 0;
		MutexList<InterruptStruct*>::iterator itr = interrupt_list.begin();
		while(itr.Next()){
			interrupt = itr->value;
			CheckInterrupt(interrupt);
			safe_delete(interrupt);
		}
		interrupt_list.clear();
	}
	if(cast_timers.size(true) > 0){
		CastTimer* cast_timer = 0;
		MutexList<CastTimer*>::iterator itr = cast_timers.begin();
		while (itr.Next()) {
			cast_timer = itr->value;
			if (cast_timer) {
				if (cast_timer->timer->Check(false)) {
					if (cast_timer->spell) {
						if (cast_timer->spell->caster && cast_timer->spell->caster->IsPlayer()) {
							
							Client* client = ((Player*)cast_timer->spell->caster)->GetClient();
							if(client) {
								PacketStruct* packet = configReader.getStruct("WS_FinishCastSpell", client->GetVersion());
								if (packet) {
									packet->setMediumStringByName("spell_name", cast_timer->spell->spell->GetSpellData()->name.data.c_str());
									client->QueuePacket(packet->serialize());
									safe_delete(packet);
								}
							}
						}
						if (cast_timer->spell && cast_timer->spell->caster)
							cast_timer->spell->caster->IsCasting(false);
						cast_timer->delete_timer = true;

						LuaSpell* timed_spell = cast_timer->spell;
						bool caster_removed = timed_spell->caster && timed_spell->caster->IsRemovedNonPlayer();
						if (!CastProcessedSpell(timed_spell, false, cast_timer->in_heroic_opp) && caster_removed) {
							// refused because its caster was removed: cleaned up as the instant path cleans up a refused cast
							RemoveSpellScriptTimerBySpell(timed_spell);
							DeleteSpell(timed_spell);
							cast_timer->spell = nullptr;
						}
					}
					else if (cast_timer->entity_command) {
						cast_timer->delete_timer = true;
						Spawn* target = cast_timer->zone->GetSpawnByID(cast_timer->target_id);
						CastProcessedEntityCommand(cast_timer->entity_command, cast_timer->caster, target, cast_timer->in_heroic_opp);
					}
				}
				if (cast_timer->delete_timer) {
					safe_delete(cast_timer->timer);
					LuaSpell* cast_spell = cast_timer->spell;
					if(cast_spell && !cast_spell->has_proc) {
						// a spell that leaves nothing behind (no duration or effect, no script timer) gives its Lua state
						// back, as an instant cast does; otherwise each such cast kept a state for good and the next
						// cast of the script loaded a new one
						SpellData* data = cast_spell->spell ? cast_spell->spell->GetSpellData() : nullptr;
						bool keeps_state = !data || data->duration1 > 0 || data->duration_until_cancel ||
										   cast_spell->spell->GetSpellDuration() > 0 || data->spell_book_type == SPELL_BOOK_TYPE_NOT_SHOWN ||
										   SpellScriptTimersHasSpell(cast_spell);
						lua_interface->RemoveCurrentSpell(cast_spell->state, cast_spell, true, false, !keeps_state);
					}
					// freed a second later: removed inside this loop, the timer stays listed until the loop ends, and a
					// new CastTimer given the same address by then would be skipped by Add (it is "already listed")
					cast_timers.Remove(cast_timer, true, TIMER_FREE_DELAY_MS);
				}
			}
		}
	}
	if (recast_timers.size(true) > 0) {
		RecastTimer* recast_timer = 0;
		MutexList<RecastTimer*>::iterator itr = recast_timers.begin();
		vector<Spell*>::iterator remove_recast_itr;
		while(itr.Next()){
			recast_timer = itr->value;
			if(recast_timer->timer->Check(false)){
				MaintainedEffects* effect = 0;
				if(recast_timer->caster && !recast_timer->stay_locked && (!(effect = recast_timer->caster->GetMaintainedSpell(recast_timer->spell_id)) || !effect->spell->spell->GetSpellData()->duration_until_cancel))
					UnlockSpell(recast_timer->client, recast_timer->spell_id, recast_timer->linked_timer);
				safe_delete(recast_timer->timer);
				recast_timers.Remove(recast_timer, true, TIMER_FREE_DELAY_MS);
			}
		}
	}
	if(spell_que.size(true) > 0){
		MutexMap<Entity*, Spell*>::iterator itr = spell_que.begin();
		while(itr.Next()){
			// a spell queued during its own cast is on reuse once that cast ends: dropped, as a press on reuse
			if(!itr->first->IsCasting() && !IsRecovering(itr->first) && IsOnRecast(itr->second, itr->first)){
				Spell* dropped = itr->second;
				Entity* caster = itr->first;
				RemoveSpellFromQueue(dropped, caster);
				if(caster->IsPlayer() && caster->GetZone())
					caster->GetZone()->SendSpellFailedPacket(((Player*)caster)->GetClient(), SPELL_ERROR_NOT_READY);
				LogCastRefusal(caster, dropped, CastErrorName(SPELL_ERROR_NOT_READY));
				continue;
			}

			// IsReady checks the casting flag first, and resets it when no cast is in progress
			if(IsReady(itr->second, itr->first) && !IsRecovering(itr->first)){
				RemoveSpellFromQueue(itr->second, itr->first);
				ProcessSpell(itr->first->GetZone(), itr->second, itr->first, itr->first->GetTarget());
			}
		}
	}

	// Check solo HO timers
	MSoloHO.writelock(__FUNCTION__, __LINE__);
	if (m_soloHO.size() > 0) {
		map<Client*, HeroicOP*>::iterator itr = m_soloHO.begin();
		while (itr != m_soloHO.end()) {
			if (itr->second->GetWheel() && Timer::GetCurrentTime2() >= (itr->second->GetStartTime() + (itr->second->GetTotalTime() * 1000))) {
				itr->second->SetComplete(1);
				ClientPacketFunctions::SendHeroicOPUpdate(itr->first, itr->second);
				safe_delete(itr->second);
				itr = m_soloHO.erase(itr);
				continue;
			}
			else
				itr++;
		}
	}
	MSoloHO.releasewritelock(__FUNCTION__, __LINE__);

	// Check group HO timers
	MGroupHO.writelock(__FUNCTION__, __LINE__);
	if (m_groupHO.size() > 0) {
		map<int32, HeroicOP*>::iterator itr = m_groupHO.begin();
		while (itr != m_groupHO.end()) {
			if (itr->second->GetWheel() && Timer::GetCurrentTime2() >= (itr->second->GetStartTime() + (itr->second->GetTotalTime() * 1000))) {
				itr->second->SetComplete(1);

				world.GetGroupManager()->GroupLock(__FUNCTION__, __LINE__);
				deque<GroupMemberInfo*>::iterator itr2;
				PlayerGroup* group = world.GetGroupManager()->GetGroup(itr->first);
				if (group)
				{
					group->MGroupMembers.readlock(__FUNCTION__, __LINE__);
					deque<GroupMemberInfo*>* members = group->GetMembers();
					for (itr2 = members->begin(); itr2 != members->end(); itr2++) {
						if ((*itr2)->client)
							ClientPacketFunctions::SendHeroicOPUpdate((*itr2)->client, itr->second);
					}
					group->MGroupMembers.releasereadlock(__FUNCTION__, __LINE__);
				}
				world.GetGroupManager()->ReleaseGroupLock(__FUNCTION__, __LINE__);

				safe_delete(itr->second);
				itr = m_groupHO.erase(itr);
				continue;
			}
			else
				itr++;
		}
	}
	MGroupHO.releasewritelock(__FUNCTION__, __LINE__);

	MSpellProcess.unlock_shared();
}
bool SpellProcess::IsReady(Spell* spell, Entity* caster){
	if(caster->IsCasting()) {
		bool has_cast_timer = false;
		MutexList<CastTimer*>::iterator cast_itr = cast_timers.begin();
		while(cast_itr.Next()){
			CastTimer* cast_timer = cast_itr->value;
			if(!cast_timer || cast_timer->delete_timer)
				continue;

			bool casts_spell = cast_timer->spell && cast_timer->spell->caster == caster;
			bool casts_command = cast_timer->entity_command && cast_timer->caster && cast_timer->caster->GetPlayer() == caster;
			if(casts_spell || casts_command) {
				has_cast_timer = true;
				break;
			}
		}

		// a timer added while another thread iterates the list is listed on the next update, so the flag is only
		// reset once it has stayed without a timer for CASTING_RESET_MS
		int32 now = Timer::GetCurrentTime2();
		std::lock_guard<std::mutex> guard(casting_without_timer_mutex);
		if(has_cast_timer) {
			casting_without_timer.erase(caster);
			return false;
		}

		auto since = casting_without_timer.find(caster);
		if(since == casting_without_timer.end()) {
			casting_without_timer[caster] = now;
			return false;
		}
		if(now - since->second < CASTING_RESET_MS) {
			return false;
		}

		casting_without_timer.erase(since);
		LogWrite(SPELL__WARNING, 0, "Spell", "%s was flagged as casting with no cast in progress for %u ms: cast state reset.", caster->GetName(), CASTING_RESET_MS);
		caster->IsCasting(false);
	}
	return !IsOnRecast(spell, caster);
}

bool SpellProcess::IsOnRecast(Spell* spell, Entity* caster) {
	MutexList<RecastTimer*>::iterator itr = recast_timers.begin();
	while(itr.Next()){
		RecastTimer* recast_timer = itr->value;
		if(recast_timer && (recast_timer->spell == spell || recast_timer->spell_id == spell->GetSpellID()) &&
			recast_timer->caster == caster)
			return true;
	}
	return false;
}
void SpellProcess::StartRecovery(LuaSpell* spell) {
	if (!spell || !spell->spell || !spell->caster || !spell->caster->IsPlayer() || spell->script_cast)
		return;

	SpellData* data = spell->spell->GetSpellData();
	if (!data || data->recovery <= 0.0f || data->spell_book_type == SPELL_BOOK_TYPE_TRADESKILL)
		return;

	// recovery is in tenths of a second; ABILITYRECOVERYSPEED (663) is a percentage that shortens it
	float factor = 1.0f - (spell->caster->GetInfoStruct()->get_recovery_speed() / 100.0f);
	if (factor < 0.0f)
		factor = 0.0f;
	else if (factor > 2.0f)
		factor = 2.0f;

	int32 recovery_ms = (int32)(data->recovery * 100.0f * factor);
	if (recovery_ms == 0)
		return;

	std::lock_guard<std::mutex> guard(recovering_until_mutex);
	recovering_until[spell->caster] = Timer::GetCurrentTime2() + recovery_ms;
}

bool SpellProcess::IsRecovering(Entity* caster) {
	if (!caster)
		return false;

	std::lock_guard<std::mutex> guard(recovering_until_mutex);
	auto itr = recovering_until.find(caster);
	if (itr == recovering_until.end())
		return false;

	if ((sint32)(Timer::GetCurrentTime2() - itr->second) >= 0) {
		recovering_until.erase(itr);
		return false;
	}
	return true;
}

void SpellProcess::RefuseCast(ZoneServer* zone, Client* client, Entity* caster, Spell* spell, int16 error) {
	if (zone)
		zone->SendSpellFailedPacket(client, error);

	LogCastRefusal(caster, spell, CastErrorName(error));
}

void SpellProcess::LogCastRefusal(Entity* caster, Spell* spell, const char* reason) {
	if (!caster || !caster->IsPlayer() || !spell)
		return;

	int32 char_id = ((Player*)caster)->GetCharacterID();
	int32 now = Timer::GetCurrentTime2();
	int32 left_out = 0;
	{
		std::lock_guard<std::mutex> guard(cast_log_mutex);

		if (cast_log_windows.size() > CAST_LOG_PRUNE_SIZE) {
			for (auto itr = cast_log_windows.begin(); itr != cast_log_windows.end();) {
				if ((sint32)(now - itr->second.start) > CAST_LOG_IDLE_MS)
					itr = cast_log_windows.erase(itr);
				else
					itr++;
			}
		}

		CastLogWindow& window = cast_log_windows[char_id];
		if (window.lines == 0 || (sint32)(now - window.start) >= CAST_LOG_WINDOW_MS) {
			window.start = now;
			window.lines = 0;
		}

		if (window.lines >= CAST_LOG_MAX_LINES) {
			window.left_out++;
			return;
		}

		window.lines++;
		left_out = window.left_out;
		window.left_out = 0;
	}

	if (left_out > 0) {
		LogWrite(SPELL__INFO, 0, "Spell", "Cast not started: %s, %s (%u): %s (%d earlier lines left out)", caster->GetName(),
				 spell->GetName(), spell->GetSpellID(), reason, left_out);
	}
	else {
		LogWrite(SPELL__INFO, 0, "Spell", "Cast not started: %s, %s (%u): %s", caster->GetName(), spell->GetName(),
				 spell->GetSpellID(), reason);
	}
}

const char* SpellProcess::CastErrorName(int16 error) {
	switch (error) {
		case SPELL_ERROR_INTERRUPTED: return "interrupted";
		case SPELL_ERROR_TAKE_EFFECT_MOREPOWERFUL: return "a stronger effect is already on the target";
		case SPELL_ERROR_NOT_ALIVE: return "target not alive";
		case SPELL_ERROR_NOT_DEAD: return "target not dead";
		case SPELL_ERROR_ALREADY_CASTING: return "already casting";
		case SPELL_ERROR_RECOVERING: return "recovering";
		case SPELL_ERROR_NON_COMBAT_ONLY: return "not in combat";
		case SPELL_ERROR_CANNOT_CAST_STUNNED: return "stunned";
		case SPELL_ERROR_CANNOT_CAST_STIFFLED: return "stifled";
		case SPELL_ERROR_NOT_READY: return "not ready";
		case SPELL_ERROR_CANT_SEE_TARGET: return "cannot see the target";
		case SPELL_ERROR_ONLY_WHEN_CRAFTING: return "only when crafting";
		case SPELL_ERROR_CANNOT_CAST_FEARED: return "feared";
		case SPELL_ERROR_NO_ELIGIBLE_TARGET: return "no eligible target";
		case SPELL_ERROR_NO_TARGETS_IN_RANGE: return "no targets in range";
		case SPELL_ERROR_TOO_CLOSE: return "too close";
		case SPELL_ERROR_TOO_FAR_AWAY: return "too far away";
		case SPELL_ERROR_TARGET_INVULNERABLE: return "target invulnerable";
		case SPELL_ERROR_NOT_A_FRIEND: return "target not a friend";
		case SPELL_ERROR_NOT_AN_ENEMY: return "target not an enemy";
		case SPELL_ERROR_NOT_ENOUGH_POWER: return "not enough power";
		case SPELL_ERROR_NOT_ENOUGH_HEALTH: return "not enough health";
		case SPELL_ERROR_NOT_ENOUGH_CONC: return "not enough concentration";
		case SPELL_ERROR_NOT_ENOUGH_SAVAGERY: return "not enough savagery";
		case SPELL_ERROR_NOT_ENOUGH_DISSONANCE: return "not enough dissonance";
		case SPELL_ERROR_ALREADY_CAST: return "a rez is already pending on the target";
		default: break;
	}

	static thread_local char unnamed[24];
	snprintf(unnamed, sizeof(unnamed), "error %d", error);
	return unnamed;
}

void SpellProcess::RecordRecast(Player* player, int32 spell_id, int32 recast_ms) {
	if (!player || recast_ms <= 0)
		return;

	int32 char_id = player->GetCharacterID();
	sint64 now = EpochMs();
	sint64 expires_at = now + recast_ms;
	{
		std::lock_guard<std::mutex> guard(saved_recasts_mutex);
		std::map<int32, SavedRecast>& spells = saved_recasts[char_id];
		for (auto itr = spells.begin(); itr != spells.end();) {
			if (itr->second.expires_at_ms <= now)
				itr = spells.erase(itr);
			else
				itr++;
		}
		spells[spell_id] = SavedRecast{expires_at, recast_ms};
	}

	if (recast_ms >= SAVED_RECAST_DB_MIN_MS)
		database.SaveCharacterRecast(char_id, spell_id, expires_at, recast_ms);
}

void SpellProcess::RestoreRecasts(Client* client) {
	if (!client || !client->GetPlayer())
		return;

	Player* player = client->GetPlayer();
	int32 char_id = player->GetCharacterID();
	sint64 now = EpochMs();

	bool load_db = false;
	{
		std::lock_guard<std::mutex> guard(saved_recasts_mutex);
		load_db = saved_recasts_loaded.insert(char_id).second;
	}

	// read outside the lock: a running reuse recorded meanwhile is newer than the row and wins
	if (load_db) {
		vector<SavedRecastRow> rows;
		database.LoadCharacterRecasts(char_id, now, rows);

		std::lock_guard<std::mutex> guard(saved_recasts_mutex);
		std::map<int32, SavedRecast>& spells = saved_recasts[char_id];
		for (const SavedRecastRow& row : rows) {
			if (spells.count(row.spell_id) == 0)
				spells[row.spell_id] = SavedRecast{row.expires_at_ms, row.total_ms};
		}
	}

	struct Running {
		int32 spell_id;
		int32 remaining_ms;
		int32 total_ms;
	};
	vector<Running> running;
	{
		std::lock_guard<std::mutex> guard(saved_recasts_mutex);
		auto char_itr = saved_recasts.find(char_id);
		if (char_itr == saved_recasts.end())
			return;

		std::map<int32, SavedRecast>& spells = char_itr->second;
		for (auto itr = spells.begin(); itr != spells.end();) {
			sint64 remaining = itr->second.expires_at_ms - now;
			if (remaining <= 0) {
				itr = spells.erase(itr);
				continue;
			}

			running.push_back(Running{itr->first, (int32)remaining, itr->second.total_ms});
			itr++;
		}

		if (spells.empty())
			saved_recasts.erase(char_itr);
	}

	for (const Running& entry : running) {
		int8 tier = player->GetSpellTier(entry.spell_id);
		if (!tier)
			continue;

		Spell* spell = master_spell_list.GetSpell(entry.spell_id, tier);
		if (!spell)
			continue;

		player->RestoreSpellRecast(entry.spell_id, entry.remaining_ms, entry.total_ms);

		// a player back from linkdead kept its zone timers
		if (IsOnRecast(spell, player))
			continue;

		RecastTimer* timer = new RecastTimer;
		timer->caster = player;
		timer->client = client;
		timer->spell = spell;
		timer->timer = new Timer(entry.remaining_ms);
		timer->spell_id = entry.spell_id;
		timer->linked_timer = spell->GetSpellData()->linked_timer;
		timer->type_group_spell_id = spell->GetSpellData()->type_group_spell_id;
		timer->stay_locked = spell->GetStayLocked();
		recast_timers.Add(timer);
	}

	if (!running.empty())
		LogWrite(SPELL__INFO, 0, "Spell", "%s: %u reuse timers restored", player->GetName(), (int32)running.size());
}

void SpellProcess::CheckRecast(Spell* spell, Entity* caster, float timer_override, bool check_linked_timers) {
	if(spell && caster && spell->GetSpellData()->recast > 0.0f){
		RecastTimer* timer = new RecastTimer;
		timer->caster = caster;
		if(caster->IsPlayer())
			timer->client = ((Player*)caster)->GetClient();
		else
			timer->client = 0;
		timer->spell = spell;
		int32 recast_time = static_cast<int32>(spell->GetSpellData()->recast * 1000.0f);
		
		if(timer_override == 0.0f) {
			recast_time = spell->CalculateRecastTimer(caster);
			timer->timer = new Timer(recast_time);
		}
		else {
			recast_time = spell->CalculateRecastTimer(caster, timer_override);
			timer->timer = new Timer(recast_time);
		}
		
		if(recast_time < 1) {
			safe_delete(timer->timer);
			safe_delete(timer);
		}
		else {
			timer->type_group_spell_id = spell->GetSpellData()->type_group_spell_id;
			timer->linked_timer = spell->GetSpellData()->linked_timer;
			timer->spell_id = spell->GetSpellID();
			timer->stay_locked = spell->GetStayLocked();
			recast_timers.Add(timer);
		}
		if(caster->IsPlayer()){
			if(recast_time < 1) {
				((Player*)caster)->UnlockSpell(spell);
			}
			else {
				((Player*)caster)->LockSpell(spell, recast_time);
				RecordRecast((Player*)caster, spell->GetSpellID(), recast_time);
			}
			if (check_linked_timers && spell->GetSpellData()->linked_timer > 0) {
				vector<Spell*> linkedSpells = ((Player*)caster)->GetSpellBookSpellsByTimer(spell, spell->GetSpellData()->linked_timer);
				for (int8 i = 0; i < linkedSpells.size(); i++) {
					Spell* spell2 = linkedSpells.at(i);
					if (spell2)
						CheckRecast(spell2, caster, static_cast<float>(recast_time), false);
				}
			}
		}
	}
}
void SpellProcess::CheckInterrupt(InterruptStruct* interrupt){
	if(!interrupt || !interrupt->interrupted || !interrupt->interrupted->IsEntity())
		return;
	Entity* entity = (Entity*)interrupt->interrupted;
	Client* client = nullptr;
	
	if(entity->IsPlayer()) {
		client = ((Player*)entity)->GetClient();
	}
	
	if(entity->IsPlayer() && client)
		SendFinishedCast(GetLuaSpell(entity), client);
	RemoveSpellTimersFromSpawn(entity, false);
	entity->IsCasting(false);
	entity->GetZone()->SendInterruptPacket(entity, interrupt->spell);
	if(interrupt->error_code > 0 && client)
		entity->GetZone()->SendSpellFailedPacket(client, interrupt->error_code);
	if(entity->IsPlayer())
	{
		((Player*)entity)->UnlockSpell(interrupt->spell->spell);
		if(client) {
			SendSpellBookUpdate(client);
		}
	}
}

bool SpellProcess::DeleteCasterSpell(Spawn* caster, Spell* spell, string reason){

	bool ret = false;
	// need to use size(true) to get pending updates to the list as well
	if (caster && spell && active_spells.size() > 0) {
		LuaSpell* lua_spell = 0;
		MutexList<LuaSpell*>::iterator itr = active_spells.begin();
		while (itr.Next()){
			lua_spell = itr->value;
			if (lua_spell->spell == spell && lua_spell->caster == caster) {
				ret = DeleteCasterSpell(lua_spell, reason);
				break;
			}
		}
	}
	return ret;
}


bool SpellProcess::DeleteCasterSpell(LuaSpell* spell, string reason, bool removing_all_spells, Spawn* remove_target, bool zone_shutting_down, bool shared_lock_spell){
	if(shared_lock_spell && !removing_all_spells) {
		MSpellProcess.lock_shared();
	}

	bool ret = false;
	Spawn* target = 0;
	bool target_valid = false;

	if(spell) {
		std::string spellName;
		if(spell->spell)
			spellName = std::string(spell->spell->GetName());
		LogWrite(SPELL__INFO, 0, "Spell", "SpellProcess::DeleteCasterSpell Spell: %s, Reason: %s, RemoveTarget: %s.", 
										spellName.c_str(), reason.c_str(), remove_target ? "Yes" : "All");
		if(remove_target) {
		for (int32 id : spell->GetTargets()) {
				if(remove_target->GetID() == id) {
					LogWrite(SPELL__INFO, 0, "Spell", "SpellProcess::DeleteCasterSpell RemoveTarget Spell: %s, Reason: %s, Target: %s.", 
												spellName.c_str(), reason.c_str(), remove_target->GetName());
					if(remove_target->IsEntity()){
						spell->RemoveTarget(remove_target->GetID());
						lua_interface->RemoveSpawnFromSpell(spell, remove_target);
					}
					target_valid = true;
					break;
				}
			}
			if(shared_lock_spell && !removing_all_spells) {
				MSpellProcess.unlock_shared();
			}
			return target_valid;
		}
		if (!zone_shutting_down && spell->caster) { // spell->caster ptr cannot be trusted during zone shutdown
			if(spell->caster) {
				if(spell->caster->GetThreatTransfer() && spell->caster->GetThreatTransfer()->Spell == spell) {
					spell->caster->SetThreatTransfer(nullptr);
				}
				if (spell->spell && spell->spell->GetSpellData()->cast_type == SPELL_CAST_TYPE_TOGGLE){
					
					int8 actual_concentration = spell->spell->GetSpellData()->req_concentration;

					// a free cast took no concentration, so it gives none back
					if (actual_concentration > 0 && !spell->free_cast)
					{
						int8 curConcentration = spell->caster->GetInfoStruct()->get_cur_concentration();
						if(curConcentration >= actual_concentration)
						{
							spell->caster->GetInfoStruct()->set_cur_concentration(curConcentration - actual_concentration);
							if (spell->caster->IsPlayer()&& spell->caster->GetZone())
								spell->caster->GetZone()->TriggerCharSheetTimer();
						}
					}
					if(!spell->spell->GetSpellData()->duration_until_cancel)
					{
						CheckRecast(spell->spell, spell->caster);
						if (spell->caster && spell->caster->IsPlayer())
							SendSpellBookUpdate(((Player*)spell->caster)->GetClient());
					}
				}
				if(spell->spell && IsReady(spell->spell, spell->caster) && spell->caster->IsPlayer()) {
					((Player*)spell->caster)->UnlockSpell(spell->spell);
					SendSpellBookUpdate(((Player*)spell->caster)->GetClient());
				}
			
				spell->caster->RemoveProc(0, spell);
				spell->caster->RemoveMaintainedSpell(spell);
				CheckRemoveTargetFromSpell(spell, removing_all_spells, removing_all_spells);
			}
			
			ZoneServer* zone = spell->zone;
			if(zone) {
			LogWrite(SPELL__DEBUG, 0, "Spell", "SpellProcess::DeleteCasterSpell RemoveTargets Spell: %s.", 
										spellName.c_str());
            for (int32 id : spell->GetTargets()) {
					target = zone->GetSpawnByID(id);
					if(target && target->IsEntity()){
						LogWrite(SPELL__INFO, 0, "Spell", "SpellProcess::DeleteCasterSpell RemoveTargets Spell: %s, Reason: %s, CurrentTarget: %s (%u).", 
													spellName.c_str(), reason.c_str(), target->GetName(), id);
						spell->RemoveTarget(target->GetID());
						lua_interface->RemoveSpawnFromSpell(spell, target);
					}
					else{
						LogWrite(SPELL__INFO, 0, "Spell", "SpellProcess::DeleteCasterSpell RemoveTarget Spell: %s, Reason: %s, CurrentTarget: ??Unknown??.", 
													spellName.c_str(), reason.c_str());
						spell->RemoveTarget(spell->caster->GetID());
						lua_interface->RemoveSpawnFromSpell(spell, spell->caster);
					}
					if(target && target->IsPlayer() && spell->spell && spell->spell->GetSpellData()->fade_message.length() > 0){
						Client* client = ((Player*)target)->GetClient();
						if(client){
							string fade_message = spell->spell->GetSpellData()->fade_message;
							ReplaceEffectTokens(fade_message, spell->caster, target);					
							client->Message(CHANNEL_SPELLS_OTHER, fade_message.c_str());
						}
					}
					if (target && target->IsPlayer() && spell->spell && spell->spell->GetSpellData()->fade_message_others.length() > 0) {
						Client* client = ((Player*)target)->GetClient();
						if (client) {
							string fade_message_others = spell->spell->GetSpellData()->fade_message_others;
							ReplaceEffectTokens(fade_message_others, spell->caster, target);
							if(spell->caster->GetZone()) {
								spell->caster->GetZone()->SimpleMessage(CHANNEL_SPELLS_OTHER, fade_message_others.c_str(), target, 50);
							}
						}
					}
				}
			}
			ret = true;
		}
		if(lua_interface && !zone_shutting_down) {
			lua_interface->RemoveSpell(spell, true, SpellScriptTimersHasSpell(spell), reason, removing_all_spells);

			// DeletePendingSpells frees the spell up to 5 s later; out of the active list now, nothing can expire it again
			// in between (RemoveSpellTimersFromSpawn at a camp or death would run its remove() a second time)
			active_spells.Remove(spell);
		}

		// removing the targets above queued them again (RemoveSpellEffect); the spell has none left, so a later
		// CheckRemoveTargetFromSpell would only delete it a second time as "purged"
		ClearRemoveTargets(spell);
	}
	
	if(shared_lock_spell && !removing_all_spells) {
		MSpellProcess.unlock_shared();
	}
	return ret;
}

bool SpellProcess::ProcessSpell(LuaSpell* spell, bool first_cast, const char* function, SpellScriptTimer* timer, bool all_targets) {
	bool ret = false;

	// the script mutex is not recursive: running this spell's script again from inside itself would hang the zone
	if (SpellScriptLock::RunningOnThisThread(spell)) {
		LogWrite(SPELL__ERROR, 0, "Spell", "SpellProcess::ProcessSpell: the script of '%s' is already running on this thread, %s skipped",
				(spell->spell != nullptr) ? spell->spell->GetName() : "Unknown", function ? function : "cast");
		return false;
	}

	SpellScriptLock script_lock(spell);
	if(!spell->state)
	{
		LogWrite(SPELL__ERROR, 0, "Spell", "Error: State is NULL!  SpellProcess::ProcessSpell for Spell '%s'", (spell->spell != nullptr) ? spell->spell->GetName() : "Unknown");
	}
	else if(lua_interface && !spell->interrupted){
		if(all_targets)
		{
			for (int32 id : spell->GetTargets()) {
				if(spell->zone) {
					Spawn* altSpawn = spell->zone->GetSpawnByID(id);
					if(altSpawn)
					{
						std::string functionCall = ApplyLuaFunction(spell, first_cast, function, timer, altSpawn);
						if(functionCall.length() < 1) {
							ret = false;
							lua_interface->ResetFunctionStack(spell->state);
						}
						else
							ret = lua_interface->CallSpellProcess(spell, 2 + spell->spell->GetLUAData()->size(), functionCall);
					}
				}
			}
			return ret;
		}
		std::string functionCall = ApplyLuaFunction(spell, first_cast, function, timer);
		if(functionCall.length() < 1) {
			ret = false;
			lua_interface->ResetFunctionStack(spell->state);
		}
		else
			ret = lua_interface->CallSpellProcess(spell, 2 + spell->spell->GetLUAData()->size(), functionCall);
	}
	return ret;
}

std::string SpellProcess::ApplyLuaFunction(LuaSpell* spell, bool first_cast, const char* function, SpellScriptTimer* timer, Spawn* altTarget)
{
	std::string functionCall = lua_interface->AddSpawnPointers(spell, first_cast, false, function, timer, false, altTarget);
	if(functionCall.length() > 0) {
		vector<LUAData*>* data = spell->spell->GetLUAData();
		for(int32 i=0;i<data->size();i++){
			switch(data->at(i)->type){
				case 0:{
					lua_interface->SetSInt32Value(spell->state, data->at(i)->int_value);
					break;
				}
				case 1:{
					lua_interface->SetFloatValue(spell->state, data->at(i)->float_value);
					break;
				}
				case 2:{
					lua_interface->SetBooleanValue(spell->state, data->at(i)->bool_value);
					break;
				}
				case 3:{
					lua_interface->SetStringValue(spell->state, data->at(i)->string_value.c_str());
					break;
				}
					default:{
					LogWrite(SPELL__ERROR, 0, "Spell", "Error: Unknown LUA Type '%i' in SpellProcess::ProcessSpell for Spell '%s'", (int)data->at(i)->type, spell->spell->GetName());
					return string("");
				}
			}
		}
	}
	return functionCall;
}

bool SpellProcess::CastPassives(Spell* spell, Entity* caster, bool remove) {
	CastInstant(spell, caster, caster, remove, true);
	return true;
}

bool SpellProcess::CastInstant(Spell* spell, Entity* caster, Entity* target, bool remove, bool passive) {
	LuaSpell* lua_spell = 0;

	if (!remove && caster && caster->IsRemovedNonPlayer())
		return false;

	if(lua_interface)
		lua_spell = lua_interface->GetSpell(spell->GetSpellData()->lua_script.c_str());

	if(!lua_spell)
	{
		string lua_script = spell->GetSpellData()->lua_script;
		lua_script.append(".lua");
		lua_spell = 0;

		if(lua_interface)
			lua_spell = lua_interface->GetSpell(lua_script.c_str());

		if(!lua_spell) {
			LogWrite(SPELL__ERROR, 0, "Spell", "Failed to get a LuaSpell for %s (%u)", spell->GetName(), spell->GetSpellID());
			return false;
		}
		else
			spell->GetSpellData()->lua_script = lua_script;
	}

	lua_spell->caster = caster;
	lua_spell->initial_caster_level = caster->GetInfoStruct()->get_effective_level() != 0 ? caster->GetInfoStruct()->get_effective_level() : caster->GetLevel();
	lua_spell->zone = caster->GetZone();
	lua_spell->initial_caster_char_id = (caster && caster->IsPlayer()) ? ((Player*)caster)->GetCharacterID() : 0; 
	lua_spell->spell = spell;
	lua_spell->initial_target = target->GetID();
	lua_spell->initial_target_char_id = (target && target->IsPlayer()) ? ((Player*)target)->GetCharacterID() : 0;
	lua_spell->is_loaded_recast = false;
	GetSpellTargets(lua_spell);
	PrintTargets(lua_spell, "instant");

	if (!lua_spell->spell->IsCopiedSpell())
	{
		lua_getglobal(lua_spell->state, "customspell");
		if (lua_isfunction(lua_spell->state, lua_gettop(lua_spell->state))) {
			lua_pop(lua_spell->state, 1);
			Spell* tmpSpell = lua_spell->spell;
			lua_spell->spell = new Spell(lua_spell->spell);
			lua_interface->AddCustomSpell(lua_spell);
			std::string outCall = lua_interface->AddSpawnPointers(lua_spell, false, false, "customspell",0,true);
			if (outCall.length() > 0 && lua_pcall(lua_spell->state, 3, 3, 0) != 0) {
				lua_interface->RemoveCustomSpell(lua_spell->spell->GetSpellID());
				lua_interface->ResetFunctionStack(lua_spell->state);
				safe_delete(lua_spell->spell);
				lua_spell->spell = tmpSpell;
			}
			else
				lua_interface->ResetFunctionStack(lua_spell->state);
		}
		else
			lua_interface->ResetFunctionStack(lua_spell->state);
	}

	bool result = CastProcessedSpell(lua_spell, passive);
	
	caster->GetZone()->SendCastSpellPacket(lua_spell, caster);
	
	if(!result) {
		lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
		DeleteSpell(lua_spell);
		return result;
	}
		
	if(!remove)
		return result;
	
	lua_interface->RemoveSpell(lua_spell, true, SpellScriptTimersHasSpell(lua_spell));
	return true;
}

void SpellProcess::SendStartCast(LuaSpell* spell, Client* client){
	if(client){
		PacketStruct* packet = configReader.getStruct("WS_StartCastSpell", client->GetVersion());
		if(packet){
			packet->setDataByName("cast_time", spell->spell->GetSpellData()->cast_time*.01);
			packet->setMediumStringByName("spell_name", spell->spell->GetSpellData()->name.data.c_str());
			EQ2Packet* outapp = packet->serialize();
			//DumpPacket(outapp);
			client->QueuePacket(outapp);
			safe_delete(packet);	
		}
	}
}

void SpellProcess::SendFinishedCast(LuaSpell* spell, Client* client){
	if(client && spell && spell->spell && !spell->script_cast){
		if (spell->spell->GetSpellData()->cast_type == SPELL_CAST_TYPE_TOGGLE)
			UnlockAllSpells(client, spell->spell);
		else
			UnlockAllSpells(client);
		
		// half sec recast on resisted spells (not with HostileSpellResistRoll); a combat art that missed keeps its recast
		bool is_combat_art = spell->spell->GetSpellData()->type == SPELL_BOOK_TYPE_COMBAT_ART;
		if(spell->resisted && !spell->effect_rolled && !is_combat_art && spell->spell->GetSpellData()->recast > 0)
			CheckRecast(spell->spell, client->GetPlayer(), 0.5f);
		else if (!spell->interrupted)
			CheckRecast(spell->spell, client->GetPlayer());
		else if(spell->caster && spell->caster->IsPlayer())
		{
			((Player*)spell->caster)->LockSpell(spell->spell, spell->spell->CalculateRecastTimer(spell->caster));
		}
		PacketStruct* packet = configReader.getStruct("WS_FinishCastSpell", client->GetVersion());
		if(packet){
			packet->setMediumStringByName("spell_name", spell->spell->GetSpellData()->name.data.c_str());			
			client->QueuePacket(packet->serialize());
			safe_delete(packet);	
		}
		SendSpellBookUpdate(client);		
 	}
	if (spell) {
		if (!spell->interrupted) {
			// a free cast pays nothing, so it fires no power-spent proc either (TakePower fires it)
			if (!spell->free_cast) {
				TakePower(spell);
				TakeHP(spell);
				TakeSavagery(spell);
				AddDissonance(spell);
				AddConcentration(spell);
			}
			if (client && spell->spell && !spell->spell->GetSpellData()->friendly_spell) {
				// This runs after the spell has landed: if it killed the target, KillSpawn already ended combat,
				// so do not switch auto-attack back on against a corpse.
				Spawn* spell_target = client->GetPlayer()->GetZone()->GetSpawnByID(spell->initial_target);
				bool target_dead = spell_target && !spell_target->Alive();
				// a charm that landed: the target is now this player's pet, not something to auto-attack
				bool target_own_pet = spell_target && spell_target->IsNPC() && ((NPC*)spell_target)->IsPet() &&
					((NPC*)spell_target)->GetOwner() == client->GetPlayer();
				// a mesmerize breaks on damage: the caster's first swing would end it half a second after it landed
				bool target_mezzed = spell_target && spell_target->IsEntity() && ((Entity*)spell_target)->IsMezzed();
				if(!client->GetPlayer()->EngagedInCombat() && !target_dead && !target_own_pet && !target_mezzed) {
					client->GetPlayer()->InCombat(false, true);
					client->GetPlayer()->InCombat(true, false);
					client->GetPlayer()->SetRangeAttack(false);
				}
				else if(client->GetPlayer()->EngagedInCombat() && 
						client->GetPlayer()->GetRangeAttack() && spell->spell->GetSpellData()->type == SPELL_BOOK_TYPE_COMBAT_ART) {
					Spawn* target = client->GetPlayer()->GetZone()->GetSpawnByID(spell->initial_target);
					if(target) {
						float distance = client->GetPlayer()->GetDistance(target);
						if(distance <= rule_manager.GetZoneRule(client->GetCurrentZoneID(), R_Combat, MaxCombatRange)->GetFloat()) {
							client->GetPlayer()->InCombat(true, false);
							client->GetPlayer()->SetRangeAttack(false);
						}
					}
				}
			}
			if(client && spell->caster)
				client->CheckPlayerQuestsSpellUpdate(spell->spell);
		}
	}
}

void SpellProcess::LockAllSpells(Client* client){
	if(client){
		client->GetPlayer()->LockAllSpells();
		SendSpellBookUpdate(client);
	}
}

void SpellProcess::UnlockAllSpells(Client* client, Spell* exception){
	if(client)
		client->GetPlayer()->UnlockAllSpells(false, exception);
}

void SpellProcess::UnlockSpell(Client* client, Spell* spell){
	if(client && client->GetPlayer() && spell) {
		client->GetPlayer()->UnlockSpell(spell);
		SendSpellBookUpdate(client);
	}
}

void SpellProcess::UnlockSpell(Client* client, int32 spell_id, int32 link_timer_id){
	if(client && client->GetPlayer() && spell_id) {
		client->GetPlayer()->UnlockSpell(spell_id, link_timer_id);
		SendSpellBookUpdate(client);
	}
}

bool SpellProcess::CheckPower(LuaSpell* spell){
	int16 req = 0;
	if(spell->caster){
		req = spell->spell->GetPowerRequired(spell->caster);
		if(spell->caster->GetPower() >= req)
			return true;
	}
	return false;
}

bool SpellProcess::TakePower(LuaSpell* spell, int32 custom_power_req){
	int16 req = 0;
	if(spell->caster){

		if(custom_power_req)
			req = custom_power_req;
		else
			req = spell->spell->GetPowerRequired(spell->caster);
		
		if(spell->caster->GetPower() >= req){
			spell->caster->SetPower(spell->caster->GetPower() - req);
			if(spell->caster->IsPlayer() && spell->caster->GetZone())
				spell->caster->GetZone()->TriggerCharSheetTimer();
			if(req > 0) {
				spell->caster->SetLastPowerSpent(req);
				spell->caster->CheckProcs(PROC_TYPE_POWER_SPENT, spell->caster);
			}
			return true;
		}
	}
	return false;
}

bool SpellProcess::CheckHP(LuaSpell* spell) { 
   int16 req = 0; 
   if(spell->caster){  
     req = spell->spell->GetHPRequired(spell->caster); 
     if(spell->caster->GetHP() >= req)
        return true; 
   } 
   return false; 
}

bool SpellProcess::TakeHP(LuaSpell* spell, int32 custom_hp_req) { 
   int16 req = 0; 
   if(spell->caster){ 
		if(custom_hp_req)
			req = custom_hp_req;
		else
     		req = spell->spell->GetHPRequired(spell->caster); 
     if(spell->caster->GetHP() >= req){ 
        spell->caster->SetHP(spell->caster->GetHP() - req);
		if(spell->caster->IsPlayer() && spell->caster->GetZone())
			spell->caster->GetZone()->TriggerCharSheetTimer(); 
        return true; 
     } 
   } 
   return false; 
}

void SpellProcess::ChargeUpkeep(LuaSpell* spell) {
	if (!spell || !spell->spell || spell->deleted || spell->next_upkeep_time == 0xFFFFFFFF)
		return;

	SpellData* data = spell->spell->GetSpellData();
	if (!data || data->not_maintained || (data->hp_upkeep == 0 && data->power_upkeep == 0))
		return;

	// players only: NPC spell AI is tuned without upkeep
	Entity* caster = spell->caster;
	if (!caster || !caster->IsPlayer() || !caster->Alive())
		return;

	int32 interval = rule_manager.GetGlobalRule(R_Spells, UpkeepInterval)->GetInt32();
	if (interval == 0)
		return;

	int32 now = Timer::GetCurrentTime2();
	if (spell->next_upkeep_time == 0) {
		// the cast paid its own cost: the first upkeep is one interval later
		spell->next_upkeep_time = now + interval;
		if (spell->next_upkeep_time == 0 || spell->next_upkeep_time == 0xFFFFFFFF)
			spell->next_upkeep_time = 1;
		return;
	}
	// signed differences: the ms clock is a 32-bit value that wraps
	if ((sint32)(now - spell->next_upkeep_time) < 0)
		return;

	spell->next_upkeep_time += interval;
	if ((sint32)(spell->next_upkeep_time - now) <= 0)
		spell->next_upkeep_time = now + interval;
	if (spell->next_upkeep_time == 0 || spell->next_upkeep_time == 0xFFFFFFFF)
		spell->next_upkeep_time = 1;

	bool can_pay = true;
	sint32 power = caster->GetPower();
	sint32 hp = caster->GetHP();
	if (data->power_upkeep > 0 && power < data->power_upkeep)
		can_pay = false;

	// health upkeep never kills: it stops at 1 HP and the spell ends
	if (data->hp_upkeep > 0 && hp <= data->hp_upkeep) {
		if (hp > 1)
			caster->SetHP(1);
		can_pay = false;
	}

	if (can_pay) {
		if (data->power_upkeep > 0)
			caster->SetPower(power - data->power_upkeep);
		if (data->hp_upkeep > 0)
			caster->SetHP(hp - data->hp_upkeep);
	}

	if (caster->GetZone())
		caster->GetZone()->TriggerCharSheetTimer();

	if (can_pay)
		return;

	spell->next_upkeep_time = 0xFFFFFFFF;
	Client* client = ((Player*)caster)->GetClient();
	if (client) {
		if (data->power_upkeep > 0 && power < data->power_upkeep)
			client->Message(CHANNEL_COLOR_RED, "You do not have enough power to maintain %s.", spell->spell->GetName());
		else
			client->Message(CHANNEL_COLOR_RED, "You do not have enough health to maintain %s.", spell->spell->GetName());
	}
	LogWrite(SPELL__DEBUG, 0, "Spell", "%s can't pay the upkeep of %s (hp %i/%i, power %i/%i): cancelled.", caster->GetName(), spell->spell->GetName(), hp, data->hp_upkeep, power, data->power_upkeep);
	AddSpellCancel(spell);
}

bool SpellProcess::CheckConcentration(LuaSpell* spell) {
	if (spell && spell->caster) {
		int8 req = spell->spell->GetSpellData()->req_concentration;
		if(spell->caster->GetConcentrationCurrent() >= spell->caster->GetConcentrationMax()) {
			if(req) {
				return false; // req needed, no concentration or beyond our concentration
			}
			else {
				 return true; // no req set
			}
		}
		int8 current_avail = spell->caster->GetConcentrationMax() - spell->caster->GetConcentrationCurrent();
		if (current_avail >= req)
			return true;
	}
	return false;
}

bool SpellProcess::AddConcentration(LuaSpell* spell) {
	if (spell && spell->caster) {
		int8 req = spell->spell->GetSpellData()->req_concentration;
		
		if(spell->caster->GetConcentrationCurrent() >= spell->caster->GetConcentrationMax()) {
			if(req) {
				return false; // req needed, no concentration or beyond our concentration
			}
			else {
				 return true; // no req set
			}
		}
		int8 current_avail = spell->caster->GetConcentrationMax() - spell->caster->GetConcentrationCurrent();
		if (current_avail >= req) {
			spell->caster->GetInfoStruct()->set_cur_concentration(spell->caster->GetConcentrationCurrent() + req);
			if (spell->caster->IsPlayer() && spell->caster->GetZone())
				spell->caster->GetZone()->TriggerCharSheetTimer();
			LogWrite(SPELL__DEBUG, 0, "Spell", "Concentration is now %u on %s (Spell %s)", spell->caster->GetInfoStruct()->get_cur_concentration(), spell->caster->GetName(), spell->spell->GetName());
			return true;
		}
	}
	return false;
}

bool SpellProcess::CheckSavagery(LuaSpell* spell) {
	if (spell && spell->caster) {
		int16 req = spell->spell->GetSavageryRequired(spell->caster); 
		if(spell->caster->GetSavagery() >= req)
			return true; 
	}
	return false;
}

bool SpellProcess::TakeSavagery(LuaSpell* spell) { 
   int16 req = 0; 
   if(spell && spell->caster && spell->caster->IsPlayer()){ 
     req = spell->spell->GetSavageryRequired(spell->caster); 
     if(spell->caster->GetSavagery() >= req){ 
        spell->caster->SetSavagery(spell->caster->GetSavagery() - req);
		if(spell->caster->IsPlayer() && spell->caster->GetZone())
			spell->caster->GetZone()->TriggerCharSheetTimer(); 
        return true; 
     } 
   } 
   return false; 
}

bool SpellProcess::CheckDissonance(LuaSpell* spell) {
	if (spell && spell->caster) {
		int16 req = spell->spell->GetDissonanceRequired(spell->caster); 
		if(spell->caster->GetDissonance() <= req)
			return true; 
	}
	return false;
}

bool SpellProcess::AddDissonance(LuaSpell* spell) { 
   int16 req = 0; 
   if(spell && spell->caster && spell->caster->IsPlayer()){ 
     req = spell->spell->GetDissonanceRequired(spell->caster); 
     if(spell->caster->GetDissonance() >= req){ 
        spell->caster->SetDissonance(spell->caster->GetDissonance() - req);
		if(spell->caster->IsPlayer() && spell->caster->GetZone())
			spell->caster->GetZone()->TriggerCharSheetTimer(); 
        return true; 
     } 
   } 
   return false; 
}

void SpellProcess::AddSpellToQueue(Spell* spell, Entity* caster){
	if(caster && caster->IsPlayer() && spell){
		LogWrite(SPELL__DEBUG, 1, "Spell", "%s AddSpellToQueue casting %s.", caster->GetName(), spell->GetName());
		spell_que.Put(caster, spell);
		((Player*)caster)->QueueSpell(spell);
		Client* client = ((Player*)caster)->GetClient();
		if(client)
			SendSpellBookUpdate(client);
	}
}

void SpellProcess::RemoveSpellFromQueue(Spell* spell, Entity* caster, bool send_update){
	if(caster && caster->IsPlayer() && spell){
		LogWrite(SPELL__DEBUG, 1, "Spell", "%s RemoveSpellFromQueue casting %s.", caster->GetName(), spell->GetName());
		spell_que.erase(caster);
		((Player*)caster)->UnQueueSpell(spell);
		Client* client = ((Player*)caster)->GetClient();
		if(client && send_update)
			SendSpellBookUpdate(client);
	}
}

void SpellProcess::RemoveSpellFromQueue(Entity* caster, bool hostile_only) {
	if (caster && spell_que.count(caster) > 0) {
		Spell* spell = spell_que.Get(caster);
		if (spell) {
			bool remove = true;
			if (hostile_only && spell->GetSpellData()->target_type != SPELL_TARGET_ENEMY)
				remove = false;
			if (remove) {
				
				LogWrite(SPELL__DEBUG, 1, "Spell", "%s RemoveSpellFromQueue::Secondary casting %s.", caster->GetName(), spell->GetName());
				spell_que.erase(caster);
				((Player*)caster)->UnQueueSpell(spell);
				Client* client = ((Player*)caster)->GetClient();
				if (client)
					SendSpellBookUpdate(client);
			}
		}
	}
}

bool SpellProcess::CheckSpellQueue(Spell* spell, Entity* caster, bool toggle){
	if(caster->IsPlayer()){
		bool add = true;
		bool remove = false;
		Spell* prevSpell = 0;
		if(spell_que.count(caster) > 0){
			prevSpell = spell_que.Get(caster);
			// already queued: a second press dequeues it, unless toggle is off (key mashed during a cast or recovery)
			if(prevSpell == spell && !toggle)
				return true;
			remove = true;
			if(prevSpell == spell) {
				add = false;
			}
		}
		if(remove)
			RemoveSpellFromQueue(prevSpell, caster, !add);
		if(add)
		{
			AddSpellToQueue(spell, caster);		
			return true;
		}
	}
	return false;
}

void SpellProcess::SendSpellBookUpdate(Client* client){
	if(client && client->IsReadyForSpawns()){
		EQ2Packet* app = client->GetPlayer()->GetSpellBookUpdatePacket(client->GetVersion());
		if(app)
			client->QueuePacket(app);
	}
}

LuaSpell* SpellProcess::GetLuaSpell(Entity* caster){
	LuaSpell* spell = 0;
	if(caster && cast_timers.size() > 0){		
		CastTimer* cast_timer = 0;
		MutexList<CastTimer*>::iterator itr = cast_timers.begin();
		while(itr.Next()){
			 cast_timer = itr->value;
			 if(cast_timer && cast_timer->spell && cast_timer->spell->caster == caster){
				spell = cast_timer->spell;
				break;
			 }
		}
	}
	return spell;
}

Spell* SpellProcess::GetSpell(Entity* caster){
	Spell* spell = 0;
	if(cast_timers.size() > 0){		
		CastTimer* cast_timer = 0;
		MutexList<CastTimer*>::iterator itr = cast_timers.begin();
		while(itr.Next()){
			 cast_timer = itr->value;
			 if(cast_timer && cast_timer->spell && cast_timer->spell->caster == caster){
				spell = cast_timer->spell->spell;
				break;
			 }
		}
	}
	return spell;
}

void SpellProcess::PrintTargets(LuaSpell* spell, std::string stage) {
	std::vector<int32> targets = spell->GetTargets();
	if(spell->zone) {
		for (int32_t id : targets) {
			Spawn* tmp = spell->zone->GetSpawnByID(id);
			if(tmp) {
				LogWrite(SPELL__INFO, 0, "Spell", "SpellProcess::PrintTarget(%s) Spell: %s, Spawn: %s (%u) (DBID: %u).", 
										stage.c_str(), spell->spell->GetName(), tmp->GetName(), tmp->GetID(), tmp->GetDatabaseID());
			}
			else {
				LogWrite(SPELL__ERROR, 0, "Spell", "SpellProcess::PrintTarget(%s) Spell: %s SpawnID: %u - ??Unknown??.", 
										stage.c_str(), spell->spell->GetName(), id);
			}
		}
	}
}

void SpellProcess::ProcessSpell(ZoneServer* zone, Spell* spell, Entity* caster, Spawn* target, bool lock, bool harvest_spell, LuaSpell* customSpell, int16 custom_cast_time, bool in_heroic_opp, bool script_cast)
{
	if((customSpell != 0 || spell != 0) && caster)
	{
		// a removed NPC stays listed until its delete timer frees it: a spell it started now would outlive the
		// cleanup RemoveSpawn already ran, with the NPC as its caster
		if (!customSpell && caster->IsRemovedNonPlayer())
			return;

		Client* client = 0;
		//int16 version = 0;

		LuaSpell* lua_spell = 0;

		if (customSpell)
		{
			lua_spell = customSpell;
			spell = lua_spell->spell;
		}
		else if(lua_interface)
			lua_spell = lua_interface->GetSpell(spell->GetSpellData()->lua_script.c_str());

		// this will only hit if customSpell is null and we go through the lua_interface
		if(!lua_spell)
		{
			string lua_script = spell->GetSpellData()->lua_script;
			lua_script.append(".lua");

			if(lua_interface)
				lua_spell = lua_interface->GetSpell(lua_script.c_str());

			if(!lua_spell)
				return;
			else
				spell->GetSpellData()->lua_script = lua_script;
		}

		if (!target)
			target = caster;

		int8 target_type = spell->GetSpellData()->target_type;
		int8 spell_type = spell->GetSpellData()->spell_type;
		
		lua_spell->caster = caster;
		lua_spell->initial_caster_level = caster->GetInfoStruct()->get_effective_level() != 0 ? caster->GetInfoStruct()->get_effective_level() : caster->GetLevel();
		lua_spell->zone = caster->GetZone();
		lua_spell->initial_caster_char_id = (caster && caster->IsPlayer()) ? ((Player*)caster)->GetCharacterID() : 0; 
		lua_spell->spell = spell;
		lua_spell->is_loaded_recast = false;
		lua_spell->script_cast = script_cast && caster->IsPlayer();
		// cast from Lua by a spell script or a proc (script_cast), or by an item script (pending mark): free for any caster
		lua_spell->free_cast = script_cast || LuaFreeCastCall::FreeCastPending();

		int32 target_id = target->GetID();
		lua_spell->initial_target = target_id;
		lua_spell->initial_target_char_id = (target && target->IsPlayer()) ? ((Player*)target)->GetCharacterID() : 0;

		if (!harvest_spell)
			GetSpellTargets(lua_spell);
		else{
			AddLuaSpellTarget(lua_spell, target_id);
		}
			

		if (target_id == lua_spell->initial_target)
		{
			LogWrite(SPELL__DEBUG, 1, "Spell", "%s is casting %s on %s.", caster->GetName(), spell->GetName(), ( target ) ? target->GetName() : "No Target" );
		}
		else
		{
			LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Casting on %s through %s as target.", spell->GetName(), caster->GetZone()->GetSpawnByID(lua_spell->initial_target)->GetName(), target->GetName());
		}

		target = lua_spell->caster->GetZone()->GetSpawnByID(lua_spell->initial_target);

		if(caster->IsPlayer() && zone)
		{
			client = ((Player*)caster)->GetClient();
			//version = client->GetVersion();
		}

		if (!customSpell && !lua_spell->spell->IsCopiedSpell())
		{
			lua_getglobal(lua_spell->state, "customspell");
			if (lua_isfunction(lua_spell->state, lua_gettop(lua_spell->state))) {
				lua_pop(lua_spell->state, 1);
				Spell* tmpSpell = lua_spell->spell;
				lua_spell->spell = new Spell(lua_spell->spell);
				lua_interface->AddCustomSpell(lua_spell);
				std::string outCall = lua_interface->AddSpawnPointers(lua_spell, false, false, "customspell", 0, true);
				if (outCall.length() > 0 && lua_pcall(lua_spell->state, 3, 3, 0) != 0) {
					lua_interface->RemoveCustomSpell(lua_spell->spell->GetSpellID());
					lua_interface->ResetFunctionStack(lua_spell->state);
					safe_delete(lua_spell->spell);
					lua_spell->spell = tmpSpell;
				}
				else
					lua_interface->ResetFunctionStack(lua_spell->state);
			}
			else
				lua_interface->ResetFunctionStack(lua_spell->state);
		}

		//If this spell is the toggle cast type and is being toggled off, do this now
		if (spell->GetSpellData()->cast_type == SPELL_CAST_TYPE_TOGGLE)
		{
			bool ret_val = DeleteCasterSpell(caster, spell, "purged");
			
			if (ret_val)
			{
				lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
				DeleteSpell(lua_spell);
				return;
			}
		}

		// If a player is casting the spell AND spell is a tradeskill spell
		if (client && spell->GetSpellData()->spell_book_type == SPELL_BOOK_TYPE_TRADESKILL)
		{
			// If the player is currently crafting
			if (client->IsCrafting()) 
			{
				Tradeskill* tradeskill = 0;
				zone->GetTradeskillMgr()->ReadLock(__FUNCTION__, __LINE__);
				tradeskill = zone->GetTradeskillMgr()->GetTradeskill(client);

				// Can not cast a crafting spell that doesn't match the current crafting technique
				if (spell->GetSpellData()->mastery_skill != tradeskill->recipe->GetTechnique()) 
				{
					// send a message to the client, used chat_relationship to match other tradeskill messages, not sure if it is accurate though
					client->Message(CHANNEL_COLOR_CHAT_RELATIONSHIP, "You are not using %s on this recipe.", master_skill_list.GetSkill(spell->GetSpellData()->mastery_skill)->name.data.c_str());

					// Write a spell debug message on why we couldn't cast
					LogWrite(SPELL__DEBUG, 1, "Spell", "%s could not cast tradeskill spell (%s), skills did not match. spell mastery skill = %u, tradeskill technique = %u", caster->GetName(), spell->GetName(), spell->GetSpellData()->mastery_skill, tradeskill->recipe->GetTechnique());
					
					// make sure to release the lock before we return out
					zone->GetTradeskillMgr()->ReleaseReadLock(__FUNCTION__, __LINE__);
					lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
					DeleteSpell(lua_spell);
					return;
				}
				// need to make sure the lock is released if the if passed
				zone->GetTradeskillMgr()->ReleaseReadLock(__FUNCTION__, __LINE__);
			}
			else // If the player is not currently crafting
			{
				LogWrite(SPELL__DEBUG, 1, "Spell", "%s cannot cast a tradeskill spell (%s) while not crafting.", caster->GetName(), spell->GetName());
				RefuseCast(zone, client, caster, spell, SPELL_ERROR_ONLY_WHEN_CRAFTING);
				lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
				DeleteSpell(lua_spell);
				return;
			}
		}

		if (caster != target && target != NULL && !caster->CheckLoS(target))
		{
			LogWrite(SPELL__DEBUG, 1, "Spell", "%s cannot see target %s.", caster->GetName(), target->GetName());
			RefuseCast(zone, client, caster, spell, SPELL_ERROR_CANT_SEE_TARGET);
			lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
			DeleteSpell(lua_spell);
			return;
		}
		
		PrintTargets(lua_spell, "cast");
		
		LuaSpell* conflictSpell = caster->HasLinkedTimerID(lua_spell, target, (spell_type == SPELL_TYPE_DD || spell_type == SPELL_TYPE_DOT));
		if(conflictSpell)
		{
			if(conflictSpell->spell->GetSpellData()->min_class_skill_req > 0 && lua_spell->spell->GetSpellData()->min_class_skill_req > 0)
			{
				if(conflictSpell->spell->GetSpellData()->min_class_skill_req <= lua_spell->spell->GetSpellData()->min_class_skill_req)
				{
					if(lua_spell->spell->GetSpellData()->duration_until_cancel && !lua_spell->num_triggers)
					{
						if(spell->GetSpellData()->friendly_spell)
						{
							ZoneServer* zone = caster->GetZone();
							
							for (int32 id : conflictSpell->GetTargets()) {
								Spawn* tmpTarget = zone->GetSpawnByID(id);
								if(tmpTarget && tmpTarget->IsEntity())
								{
									((Entity*)tmpTarget)->RemoveEffectsFromLuaSpell(conflictSpell);
									zone->RemoveTargetFromSpell(conflictSpell, tmpTarget, false);
									CheckRemoveTargetFromSpell(conflictSpell);
									lua_interface->RemoveSpawnFromSpell(conflictSpell, tmpTarget);
								}
							}
						}
						else if(lua_spell->spell->GetSpellData()->spell_type == SPELL_TYPE_DEBUFF)
						{
							SpellCannotStack(zone, client, lua_spell->caster, lua_spell, conflictSpell);
							return;
						}
					}
				}
					else
					{
						SpellCannotStack(zone, client, lua_spell->caster, lua_spell, conflictSpell);
						return;
					}	
			}
		}

		if ((caster->IsMezzed() && !spell->CastWhileMezzed()) || (caster->IsStunned() && !spell->CastWhileStunned())) 
		{
			LogWrite(SPELL__DEBUG, 1, "Spell", "%s cannot cast (mezzed or stunned).", caster->GetName());
			RefuseCast(zone, client, caster, spell, SPELL_ERROR_CANNOT_CAST_STUNNED);
			lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
			DeleteSpell(lua_spell);
			return;
		}

		// a stifle stops spells, a daze stops combat arts; abilities and auto-attack go on under both
		if (caster->IsSpellBlockedByControl(spell))
		{
			bool stifled = spell->GetSpellData()->spell_book_type == SPELL_BOOK_TYPE_SPELL;
			LogWrite(SPELL__DEBUG, 1, "Spell", "%s cannot cast (%s).", caster->GetName(), stifled ? "stifled" : "dazed");
			RefuseCast(zone, client, caster, spell, stifled ? SPELL_ERROR_CANNOT_CAST_STIFFLED : SPELL_ERROR_CANNOT_CAST_STUNNED);
			lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
			DeleteSpell(lua_spell);
			return;
		}

		if (caster->IsFeared() && !spell->CastWhileFeared())
		{
			LogWrite(SPELL__DEBUG, 1, "Spell", "%s cannot cast (feared).", caster->GetName());
			RefuseCast(zone, client, caster, spell, SPELL_ERROR_CANNOT_CAST_FEARED);
			lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
			DeleteSpell(lua_spell);
			return;
		}

		// pressed on its own reuse: refused (not queued), as on live
		if(caster->IsPlayer() && !lua_spell->script_cast && IsOnRecast(spell, caster))
		{
			RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_READY);
			lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
			DeleteSpell(lua_spell, false);
			return;
		}

		if(caster->IsPlayer() && !lua_spell->script_cast && !IsReady(spell, caster))
		{
			LogWrite(SPELL__DEBUG, 1, "Spell", "Queuing spell for %s.", caster->GetName());
			LogCastRefusal(caster, spell, "queued behind the current cast");

			// toggle off: a second press while it waits keeps it queued (mashing a key during a cast must not cancel it)
			bool queueSpell = CheckSpellQueue(spell, caster, false);

			// the queue holds the Spell only (its release starts a new LuaSpell): this one is freed either way
			lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
			DeleteSpell(lua_spell, !queueSpell);
			return;
		}

		if (target_type != SPELL_TARGET_SELF && target_type != SPELL_TARGET_GROUP_AE && spell_type != SPELL_TYPE_ALLGROUPTARGETS && target_type != SPELL_TARGET_NONE && spell->GetSpellData()->max_aoe_targets == 0)
		{
			LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Not Self, Not Group AE, Not None, Max Targets = 0", spell->GetName());

			if (!target)
			{
				LogWrite(SPELL__DEBUG, 1, "Spell", "%s: No target.", spell->GetName());
				RefuseCast(zone, client, caster, spell, SPELL_ERROR_NO_ELIGIBLE_TARGET);
				lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
				DeleteSpell(lua_spell);
				return;
			}

			float tmpRange = spell->GetSpellData()->range;

			if (client && target != caster && !spell->GetSpellData()->range)
			{
				bool match = false;
				int tmpTier = 0;
				Spell* tmpSpell = 0;
				for (tmpTier = 0; tmpTier < spell->GetSpellTier(); tmpTier++)
				{
					tmpSpell = master_spell_list.GetSpell(spell->GetSpellData()->id, tmpTier);
					if (tmpSpell && tmpSpell->GetSpellData()->range)
					{
						match = true;
						break;
					}
				}
				if (tmpSpell)
					tmpRange = tmpSpell->GetSpellData()->range;

				if (!match)
					tmpTier = -1;

				char msg[512];
				snprintf(msg, 512, "SpellCasted without proper spell range set %s ID %i Tier %i Range obtained from tier %i range %f", spell->GetName(), spell->GetSpellID(), spell->GetSpellTier(), tmpTier, tmpRange);
				if (!world.CheckTempBugCRC(msg))
					commands.Command_ReportBug(client, new Seperator(msg));
			}

			if(caster->GetDistance(target) > tmpRange)
			{
				LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Too far.", spell->GetName());
				RefuseCast(zone, client, caster, spell, SPELL_ERROR_TOO_FAR_AWAY);
				lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
				DeleteSpell(lua_spell);
				return;
			}

			if (caster->GetDistance(target) < spell->GetSpellData()->min_range) 
			{
				LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Too close.", spell->GetName());
				RefuseCast(zone, client, caster, spell, SPELL_ERROR_TOO_CLOSE);
				lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
				DeleteSpell(lua_spell);
				return;
			}
		}

		if(target_type == SPELL_TARGET_SELF && spell->GetSpellData()->max_aoe_targets == 0)
		{
			if (harvest_spell)
			{
				LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Harvest, Target Self, Max Targets = 0", spell->GetName());

				if (!target || !target->IsGroundSpawn())
				{
					LogWrite(SPELL__DEBUG, 1, "Spell", "%s: No target or not groundspawn.", spell->GetName());
					RefuseCast(zone, client, caster, spell, SPELL_ERROR_NO_ELIGIBLE_TARGET);
					lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
					DeleteSpell(lua_spell);
					return;
				}
			}
			else
			{
				LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Target '%s' is Caster '%s'.", spell->GetName(), ( target ) ? target->GetName() : "None", caster->GetName());
				target = caster;
			}
		}

		// Is enemy spell AND direct-damage (no AE)
		if (target_type == SPELL_TARGET_ENEMY && spell->GetSpellData()->max_aoe_targets == 0)
		{
			LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Target Enemy (%s) and Max AE Targets = 0.", spell->GetName(), target->GetName());

		
			if((spell->GetSpellData()->friendly_spell && caster != target && (caster->IsPlayer() || caster->IsBot()) && (target->IsPlayer() || target->IsBot()) && 
			   ((Entity*)target)->GetInfoStruct()->get_engaged_encounter()) && 
				!IsInCasterGroupOrRaid(caster, target)) {
				LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Target (%s) is engaged in combat and cannot be assisted.", spell->GetName(), target->GetName());
				RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_A_FRIEND);
				lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
				DeleteSpell(lua_spell);
				return;
			}
			else if (spell->GetSpellData()->friendly_spell && target->IsPlayer() )
			{
				LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Is Friendly, Target is Player (%s).", spell->GetName(), target->GetName());

				if (!target->IsEntity()) 
				{
					LogWrite(SPELL__DEBUG, 1, "Spell", "%s: No target.", spell->GetName());
					RefuseCast(zone, client, caster, spell, SPELL_ERROR_NO_ELIGIBLE_TARGET);
					lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
					DeleteSpell(lua_spell);
					return;
				}
				/*if (target->appearance.attackable) {
					zone->SendSpellFailedPacket(client, SPELL_ERROR_NOT_A_FRIEND);
					return;
				}*/
			}
			else if (spell->GetSpellData()->friendly_spell && target->IsNPC() && target->appearance.attackable)
			{
				LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Is Not Friendly (friendly and NPC)", spell->GetName());

				if (target->IsPet())
				{
					if (((NPC*)target)->GetOwner() && ((NPC*)target)->GetOwner()->IsNPC())
					{
						RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_A_FRIEND);
						lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
						DeleteSpell(lua_spell);
						return;
					}
				}
				else if(((Entity*)target)->GetInfoStruct()->get_friendly_target_npc()) {
					// it's a bypass!
				}
				else if (target->IsBot() && (caster->IsPlayer() || caster->IsBot())) {
					// Needed so bots or player can cast friendly spells on bots
				}
				else if (caster->IsNPC()) {
					// npcs can cast on other npcs
				}
				else
				{
					RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_A_FRIEND);
					lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
					DeleteSpell(lua_spell);
					return;
				}
			}
			else if (spell->GetSpellData()->friendly_spell && target->IsNPC() && caster->IsNPC()) {
				// TODO: faction checks? some other checks to prevent an npc casting a friendly spell on another npc
				LogWrite(SPELL__DEBUG, 1, "Spell", "%s: NPC Cast", spell->GetName());
			}
			else
			{
				LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Is Not Friendly (catch all)", spell->GetName());

				if (!target->IsEntity())
				{
					LogWrite(SPELL__DEBUG, 1, "Spell", "%s: No target.", spell->GetName());
					RefuseCast(zone, client, caster, spell, SPELL_ERROR_NO_ELIGIBLE_TARGET);
					lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
					DeleteSpell(lua_spell);
					return;
				}

				if (caster == target || (!target->IsPlayer() && !target->appearance.attackable)) 
				{
					LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Not an Enemy (Target: %s).", spell->GetName(), target->GetName());
					RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_AN_ENEMY);
					lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
					DeleteSpell(lua_spell);
					return;
				}

				if (!target->Alive()) 
				{
					LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Target is not alive (Target: %s).", spell->GetName(), target->GetName());
					RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_ALIVE);
					lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
					DeleteSpell(lua_spell);
					return;
				}

				if (target->GetInvulnerable()) 
				{
					LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Target is invulnerable (Target: %s).", spell->GetName(), target->GetName());
					RefuseCast(zone, client, caster, spell, SPELL_ERROR_TARGET_INVULNERABLE);
					lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
					DeleteSpell(lua_spell);
					return;
				}
				
				bool attackAllowed = (Entity*)caster->AttackAllowed((Entity*)target, 0);
				if (!attackAllowed)
				{
					LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Target (%s) is player and not attackable.", spell->GetName(), target->GetName());
					RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_AN_ENEMY);
					lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
					DeleteSpell(lua_spell);
					return;
				}

				if (target->IsPet() && ((NPC*)target)->GetOwner() && ((NPC*)target)->GetOwner() == caster) {
					LogWrite(SPELL__DEBUG, 1, "Spell", "%s: Target (%s) is casters pet and not attackable by caster.", spell->GetName(), target->GetName());
					RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_AN_ENEMY);
					lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
					DeleteSpell(lua_spell);
					return;
				}
			}
		}

		if (lua_spell->GetTargetCount() == 0 && spell->GetSpellData()->max_aoe_targets == 0) 
		{
			LogWrite(SPELL__ERROR, 0, "Spell", "SpellProcess::ProcessSpell Unable to find any spell targets for spell '%s', spell type: %u, target type %u.", 
										spell->GetName(), spell->GetSpellData()->spell_type, spell->GetSpellData()->target_type);
			LogCastRefusal(caster, spell, "no spell targets");
			lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
			DeleteSpell(lua_spell);
			return;
		}

		// a group rez raises the dead group members around the caster when the cast ends: the target does not matter
		if((target_type == SPELL_TARGET_ENEMY_CORPSE || target_type == SPELL_TARGET_GROUP_CORPSE) && !IsGroupCorpseAOE(spell->GetSpellData()))
		{
			if(target->Alive())
			{
				RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_DEAD);
				lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
				DeleteSpell(lua_spell);
				return;
			}
			if(target->IsPlayer() && ((Player*)target)->GetClient() && ((Player*)target)->GetClient()->GetCurrentRez()->active){
				RefuseCast(zone, client, caster, spell, SPELL_ERROR_ALREADY_CAST);
				lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
				DeleteSpell(lua_spell);
				return;
			}
		}

		if(!lua_spell->free_cast && !CheckPower(lua_spell))
		{
			LogWrite(SPELL__WARNING, 1, "Spell", "%s: Caster Lacked Power to cast (%s).", spell->GetName(), caster->GetName());
			RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_ENOUGH_POWER);
			lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
			DeleteSpell(lua_spell);
			return;
		}

		if(!lua_spell->free_cast && !CheckHP(lua_spell))
		{ 
			LogWrite(SPELL__WARNING, 1, "Spell", "%s: Caster Lacked Health to cast (%s).", spell->GetName(), caster->GetName());
			RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_ENOUGH_HEALTH);
			lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
			DeleteSpell(lua_spell);
			return; 
		}

		if(!lua_spell->free_cast && !CheckSavagery(lua_spell))
		{
			LogWrite(SPELL__WARNING, 1, "Spell", "%s: Caster Lacked Savagery to cast (%s).", spell->GetName(), caster->GetName());
			RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_ENOUGH_SAVAGERY);
			lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
			DeleteSpell(lua_spell);
			return;
		}

		if(!lua_spell->free_cast && !CheckDissonance(lua_spell))
		{
			LogWrite(SPELL__WARNING, 1, "Spell", "%s: Caster Lacked Dissonance to cast (%s).", spell->GetName(), caster->GetName());
			RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_ENOUGH_DISSONANCE);
			lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
			DeleteSpell(lua_spell);
			return;
		}

		if(!lua_spell->free_cast && !CheckConcentration(lua_spell))
		{
			LogWrite(SPELL__WARNING, 1, "Spell", "%s: Caster Lacked Concentration to cast (%s).", spell->GetName(), caster->GetName());
			RefuseCast(zone, client, caster, spell, SPELL_ERROR_NOT_ENOUGH_CONC);
			lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
			DeleteSpell(lua_spell);
			return;
		}

		// Precast in lua
		if (lua_interface) {
			bool result = false;
			std::string outCall = lua_interface->AddSpawnPointers(lua_spell, false, true);
			// the precast function and its two arguments (Caster, Target) are on the stack; its results replace them
			int stack_base = lua_gettop(lua_spell->state) - 3;
			if (outCall.length() > 0 && lua_pcall(lua_spell->state, 2, LUA_MULTRET, 0) == 0) {
				int8 error = SPELL_ERROR_CANNOT_PREPARE;
				int first = stack_base + 1;
				int result_count = lua_gettop(lua_spell->state) - stack_base;
				if(result_count >= 1 && lua_istable(lua_spell->state, first)) {
					lua_rawgeti(lua_spell->state, first, 1);
					if(lua_isboolean(lua_spell->state, -1)) {
						result = lua_toboolean(lua_spell->state,-1);
					}
					lua_pop(lua_spell->state, 1);
					
					lua_rawgeti(lua_spell->state, first, 2);
					if(lua_isnumber(lua_spell->state, -1)) {
						error = lua_tonumber(lua_spell->state,-1);
					}
					lua_pop(lua_spell->state, 1);
				}
				else if (result_count >= 1) {
					// "return false, <error>": the first value decides, the second is the error to show.
					// A number counts as C does (0 refuses), for scripts that "return 0" to refuse
					if(lua_type(lua_spell->state, first) == LUA_TNUMBER)
						result = (lua_tonumber(lua_spell->state, first) != 0);
					else
						result = lua_toboolean(lua_spell->state, first);

					if(result_count >= 2 && lua_isnumber(lua_spell->state, first + 1) && lua_tonumber(lua_spell->state, first + 1) != 0)
						error = lua_tonumber(lua_spell->state, first + 1);
				}
				lua_interface->ResetFunctionStack(lua_spell->state);

				// need to add back support for error to be modified
				if (!result) {
					RefuseCast(zone, client, caster, spell, error);
					lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
					DeleteSpell(lua_spell);
					return;
				}
			}
			else {
				LogWrite(SPELL__DEBUG, 1, "Spell", "No precast function found for %s", lua_spell->spell->GetName());
				lua_interface->ResetFunctionStack(lua_spell->state);
			}
		}
		else
			LogWrite(SPELL__DEBUG, 1, "Spell", "Unable to do precast check as there was no lua_interface");
		
		if (custom_cast_time > 0) {
			spell->GetSpellData()->orig_cast_time = custom_cast_time;
			spell->GetSpellData()->cast_time = custom_cast_time;
		}

		//Apply casting speed mod
		spell->ModifyCastTime(caster);

		//cancel stealth effects on cast
		if(caster->IsStealthed() || caster->IsInvis())
			caster->CancelAllStealth();

		// any cast or art of the feigner's own ends a feign (a side cast from a script does not)
		if(!lua_spell->script_cast && caster->IsFeignDown())
			caster->BreakFeign();
		
		if(!lua_spell->script_cast && !lua_spell->free_cast && caster && caster->IsEntity() && caster->CheckFizzleSpell(lua_spell))
		{
			LogCastRefusal(caster, spell, "fizzled");
			caster->GetZone()->SendCastSpellPacket(0, target ? target : caster, caster);
			caster->GetZone()->SendInterruptPacket(caster, lua_spell, true);
			caster->IsCasting(false);
			
			if(caster->IsPlayer())
			{
				((Player*)caster)->UnlockSpell(spell);
				SendSpellBookUpdate(((Player*)caster)->GetClient());
			}

			// fizzle takes half
			int16 power_req = spell->GetPowerRequired(caster) / 2;
			TakePower(lua_spell, power_req);

     		int16 hp_req = spell->GetHPRequired(caster) / 2; 
			TakeHP(lua_spell, hp_req);

			lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
			DeleteSpell(lua_spell);
			return;
		}

		if(!lua_spell->script_cast) {
			SendStartCast(lua_spell, client);
			LockAllSpells(client);
		}

		if(spell->GetSpellData()->cast_time > 0 && !lua_spell->script_cast)
		{
			CastTimer* cast_timer = new CastTimer;
			cast_timer->entity_command = 0;
			cast_timer->target_id = target ? target->GetID() : 0;
			cast_timer->spell = lua_spell;
			cast_timer->spell->caster = caster;
			cast_timer->spell->initial_caster_level = caster->GetInfoStruct()->get_effective_level() != 0 ? caster->GetInfoStruct()->get_effective_level() : caster->GetLevel();
			cast_timer->spell->zone = caster->GetZone();
			cast_timer->delete_timer = false;
			cast_timer->timer = new Timer(spell->GetSpellData()->cast_time * 10);
			cast_timer->zone = zone;
			cast_timer->in_heroic_opp = in_heroic_opp;
			cast_timers.Add(cast_timer);
			if(caster)
				caster->IsCasting(true);
		}
		else
		{
			if(!CastProcessedSpell(lua_spell, false, in_heroic_opp))
			{
				lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
				DeleteSpell(lua_spell);
				return;
			}
			if(!lua_spell->has_proc) {
				lua_interface->RemoveCurrentSpell(lua_spell->state, lua_spell, true, false); 
			}
		}

		if(caster)
			caster->GetZone()->SendCastSpellPacket(lua_spell, caster);

	}
}

void SpellProcess::ProcessEntityCommand(ZoneServer* zone, EntityCommand* entity_command, Entity* caster, Spawn* target, bool lock, bool in_heroic_opp)  {
	if (zone && entity_command && caster && target && !target->IsPlayer()) {
		Client* client = ((Player*)caster)->GetClient();
		
		if(!client) {
			return;
		}
		if (caster->GetDistance(target) > entity_command->distance) {
			zone->SendSpellFailedPacket(client, SPELL_ERROR_TOO_FAR_AWAY);
			return;
		}
		if (entity_command->cast_time > 0) {
			PacketStruct* packet = configReader.getStruct("WS_StartCastSpell", client->GetVersion());
			if (packet) {
				LockAllSpells(client);
				packet->setDataByName("cast_time", entity_command->cast_time * 0.01);
				packet->setMediumStringByName("spell_name", entity_command->name.c_str());
				EQ2Packet* outapp = packet->serialize();
				client->QueuePacket(outapp);
				safe_delete(packet);

				CastTimer* cast_timer = new CastTimer;
				cast_timer->caster = client;
				cast_timer->target_id = target ? target->GetID() : 0;
				cast_timer->entity_command = entity_command;
				cast_timer->spell = 0;
				cast_timer->delete_timer = false;
				cast_timer->timer = new Timer(entity_command->cast_time * 10);
				cast_timer->zone = zone;
				cast_timer->in_heroic_opp = in_heroic_opp;
				cast_timers.Add(cast_timer);
				caster->IsCasting(true);
			}
		}
		else if (!CastProcessedEntityCommand(entity_command, client, target, in_heroic_opp))
			return;
		if (entity_command && entity_command->spell_visual > 0)
			caster->GetZone()->SendCastEntityCommandPacket(entity_command, caster->GetID(), target->GetID());
	}
}

bool SpellProcess::CastProcessedSpell(LuaSpell* spell, bool passive, bool in_heroic_opp){
	if(!spell || !spell->caster || !spell->spell || spell->interrupted)
		return false;

	// a cast queued or started by a script before RemoveSpawn does not land once its NPC caster is removed
	if(!passive && spell->caster->IsRemovedNonPlayer())
		return false;
	
	if(spell->spell->GetSpellData()->duration1 > 0){
		AddActiveSpell(spell);
	}
	
	Client* client = 0;
	if(spell->caster && spell->caster->IsPlayer())
		client = ((Player*)spell->caster)->GetClient();
	if (spell->spell->GetSpellData()->max_aoe_targets > 0 && spell->GetTargetCount() == 0) {
		GetSpellTargetsTrueAOE(spell);
		if (spell->GetTargetCount() == 0) {
			if(client && !spell->script_cast)
			{
				client->GetPlayer()->UnlockAllSpells(true);
				SendSpellBookUpdate(client);
			}
			spell->caster->GetZone()->SendSpellFailedPacket(client, SPELL_ERROR_NO_TARGETS_IN_RANGE);
			LogCastRefusal(spell->caster, spell->spell, CastErrorName(SPELL_ERROR_NO_TARGETS_IN_RANGE));
			DeleteActiveSpell(spell, true);
			return false;
		}
	}
	
	PrintTargets(spell, "castprocess");
	if(client && client->GetCurrentZone())
	{
		ZoneServer* zone = client->GetCurrentZone();
		Spawn* tmpTarget = zone->GetSpawnByID(spell->initial_target);
		int8 spell_type = spell->spell->GetSpellData()->spell_type;
		LuaSpell* conflictSpell = spell->caster->HasLinkedTimerID(spell, tmpTarget, (spell_type == SPELL_TYPE_DD || spell_type == SPELL_TYPE_DOT));
		if(conflictSpell && tmpTarget && tmpTarget->IsEntity())
		{
			if(conflictSpell->spell->GetSpellData()->min_class_skill_req > 0 && spell->spell->GetSpellData()->min_class_skill_req > 0)
			{
				if(conflictSpell->spell->GetSpellData()->min_class_skill_req <= spell->spell->GetSpellData()->min_class_skill_req)
				{
					if(spell->spell->GetSpellData()->duration_until_cancel && !spell->num_triggers)
					{
						for (int32 id : conflictSpell->GetTargets()) {
							Spawn* tmpTarget = zone->GetSpawnByID(id);
							if(tmpTarget && tmpTarget->IsEntity())
							{
								((Entity*)tmpTarget)->RemoveEffectsFromLuaSpell(conflictSpell);
								zone->RemoveTargetFromSpell(conflictSpell, tmpTarget, false);
								CheckRemoveTargetFromSpell(conflictSpell);
								lua_interface->RemoveSpawnFromSpell(conflictSpell, tmpTarget);
							}
						}
					}
				}
				else
				{
					SpellCannotStack(zone, client, spell->caster, spell, conflictSpell);
					return false;
				}
			}
		}
	}

	RollHostileSpellHits(spell);

	bool processedSpell = false;
	
	// a group rez runs cast() once per dead member, so a script that resurrects its Target raises each of them
	bool allTargets = (spell->spell->GetSpellData()->spell_type == SPELL_TYPE_ALLGROUPTARGETS) ||
		IsGroupCorpseAOE(spell->spell->GetSpellData());
	
	// effects rolled before cast() (HostileSpellResistRoll): a spell that deals damage still runs cast() when every
	// target resisted its effects, its damage rolls on its own; a control or debuff spell without damage does not
	bool runs_cast = !spell->resisted || (spell->effect_rolled && SpellDealsDamage(spell));
	if (runs_cast)
		processedSpell = ProcessSpell(spell, true, 0, 0, allTargets);

	// resisted by every target: power and the normal recast are spent and the heroic opportunity is credited,
	// but there is no effect, success message or spell icon
	bool roll_resisted = false;
	if (spell->effect_rolled && (processedSpell || spell->resisted))
		roll_resisted = SettleHostileSpellRoll(spell);

	// when the roll kept cast() from running, no timer or proc uses the spell's Lua state, so it is given back
	// now: the callers go on as for a cast that landed and would keep it forever
	if(spell->resisted && spell->spell->GetSpellData()->duration1) {
		DeleteActiveSpell(spell, runs_cast);
	}
	if(roll_resisted) {
		std::vector<int32> rolled_targets = spell->rolled_targets;
		spell->SwapTargets(rolled_targets);
	}
	// Quick hack to prevent a crash on spells that zones the caster (Gate)
	if (!spell->caster) {
		if(spell->spell->GetSpellData()->duration1)
			DeleteActiveSpell(spell, true);
		return true;
	}

	Skill* skill = spell->caster->GetSkillByID(spell->spell->GetSpellData()->mastery_skill, false);
	// trigger potential skill increase if we succeed in casting a mastery skill and it still has room to grow (against this spell)
	if(skill && skill->current_val < spell->spell->GetSpellData()->min_class_skill_req)
		spell->caster->GetSkillByID(spell->spell->GetSpellData()->mastery_skill, true);

	ZoneServer* zone = spell->caster->GetZone();
	Spawn* target = 0;
	// a script that cancelled itself in cast() (a feign death that failed its roll) already told the player why:
	// no "was successful" line and no "X cast Y on Z" line for it
	bool cancelled_in_cast = processedSpell && IsSpellCancelQueued(spell);
	if(processedSpell && !roll_resisted){
		for (int32 id : spell->GetTargets()) {
			target = zone->GetSpawnByID(id);
			if (!target)
				continue;

			if (client && client->IsZoning())
				continue;

			// TODO: Establish actual hate per spell
			// a charm that landed made the target the caster's pet: it gets no hate or encounter against its owner
			// (an owner left in the pet's encounter is cleared at its next Think, which strips its hostile spells)
			bool caster_own_pet = spell->caster && target->IsNPC() && ((NPC*)target)->IsPet() && ((NPC*)target)->GetOwner() == spell->caster;
			if (!spell->spell->GetSpellData()->friendly_spell && target->IsNPC() && !caster_own_pet) {
				if(spell->caster) {
					spell->caster->CheckEncounterState((Entity*)target);
					((NPC*)target)->AddHate((Entity*)spell->caster, 50);
				}
			}

			// passives and traits cast themselves at every zone-in and revive: no chat line for them
			if(!passive && !cancelled_in_cast && spell->spell->GetSpellData()->success_message.length() > 0){
				if(client){
					string success_message = spell->spell->GetSpellData()->success_message;
					ReplaceEffectTokens(success_message, spell->caster, target);
					client->Message(CHANNEL_SPELLS, success_message.c_str());
				}
			}
			if(!passive && !cancelled_in_cast && spell->spell->GetSpellData()->effect_message.length() > 0){
				string effect_message = spell->spell->GetSpellData()->effect_message;
				ReplaceEffectTokens(effect_message, spell->caster, target);
				
				if(spell->caster && spell->caster->GetZone()) {
					spell->caster->GetZone()->SimpleMessage(CHANNEL_SPELLS_OTHER, effect_message.c_str(), target, 50);
				}
			}
			if(target->GetZone()) {
				target->GetZone()->CallSpawnScript(target, SPAWN_SCRIPT_CASTED_ON, spell->caster, spell->spell->GetName());
			}
		}
	}
	else if(!roll_resisted){
		if (!passive)
			SendFinishedCast(spell, client);
		DeleteActiveSpell(spell, true);
		return false;
	}
	// cast() can delete the spell (it killed its own caster, whose death expires the caster's spells): it is freed
	// 10 s later, so it goes on no maintained list, effect list or active list
	bool deleted_in_cast = spell->deleted;
	if(deleted_in_cast && !spell->resisted)
		LogWrite(SPELL__WARNING, 0, "Spell", "%s was deleted during its cast (its caster died): no effect or timer is kept.", spell->spell->GetName());

	if(!deleted_in_cast && !spell->resisted && (spell->spell->GetSpellDuration() > 0 || spell->spell->GetSpellData()->duration_until_cancel || spell->spell->GetSpellData()->spell_book_type == SPELL_BOOK_TYPE_NOT_SHOWN)) {
			bool firstTarget = true;
			for (int32 id : spell->GetTargets()) {
			
			//LogWrite(SPELL__ERROR, 0, "Spell", "No precast function found for %s", ((Entity*)target)->GetName());
			target = zone->GetSpawnByID(id);
			if (!target && id == spell->caster->GetID()) {
				target = spell->caster;
			}
			if (!target) {
				if(client) {
					client->SimpleMessage(CHANNEL_COLOR_YELLOW, "Zone has not finished loading process yet.  Try again later.");
				}
				continue;
			}
			
			// also an earlier cast of a copied spell (new id per cast): recasting refreshes it instead of stacking
			SpellEffects* effect = ((Entity*)target)->GetSpellEffectOfSameSpell(spell);

			if(!effect)
				effect = ((Entity*)target)->GetSpellEffectWithLinkedTimer(spell->spell->GetSpellID(), spell->spell->GetSpellData()->linked_timer, spell->spell->GetSpellData()->type_group_spell_id, spell->caster, true);

			if (effect && effect->spell != spell && effect->tier > spell->spell->GetSpellTier()) {
				if(client) {
					spell->caster->GetZone()->SendSpellFailedPacket(client, SPELL_ERROR_TAKE_EFFECT_MOREPOWERFUL);
					client->SimpleMessage(CHANNEL_COLOR_YELLOW, "The spell did not take hold as the target already has a better spell of this type.");
					
					if (!passive)
						SendFinishedCast(spell, client);
					
					if(spell->zone)
						spell->zone->GetSpellProcess()->RemoveSpellScriptTimerBySpell(spell);
					DeleteActiveSpell(spell, true);
					return false;
				}
			}
			else{
				if(effect && effect->spell != spell) {
					// effect points into the target's effect array, which RemoveSpellEffect shifts
					LuaSpell* old_spell = effect->spell;
					if(old_spell->zone)
						old_spell->zone->GetSpellProcess()->RemoveSpellScriptTimerBySpell(old_spell);

					// off this target first, so AddSpellEffect below finds no old effect to queue for removal
					((Entity*)target)->RemoveSpellEffect(old_spell);
					((Entity*)target)->RemoveDetrimentalSpell(old_spell);
					DeleteActiveSpell(old_spell, true);
				}
				if (firstTarget) {
					spell->caster->AddMaintainedSpell(spell);
				}
				firstTarget = false;
				((Entity*)target)->AddSpellEffect(spell);
				if(spell->spell->GetSpellData()->det_type > 0)
					((Entity*)target)->AddDetrimentalSpell(spell);
			}
		}

		if (spell->num_triggers > 0)
			ClientPacketFunctions::SendMaintainedExamineUpdate(client, spell->slot_pos, spell->num_triggers, 0);
		if (spell->damage_remaining > 0)
			ClientPacketFunctions::SendMaintainedExamineUpdate(client, spell->slot_pos, spell->damage_remaining, 1);

		spell->caster->GetZone()->TriggerCharSheetTimer();
	}
	spell->num_calls = 1;
	if(!deleted_in_cast && !spell->resisted && spell->spell->GetSpellData()->duration1 > 0){
		spell->end_time = Timer::GetCurrentTime2() + spell->spell->GetSpellData()->duration1 * 100;
		spell->timer.Start();
		// a tick longer than the duration never comes: the timer then fires at the end time only
		if(spell->spell->GetSpellData()->call_frequency > 0 && spell->spell->GetSpellData()->call_frequency <= spell->spell->GetSpellData()->duration1)
			spell->timer.SetTimer(spell->spell->GetSpellData()->call_frequency*100);
		else if(spell->spell->GetSpellData()->call_frequency > 0)
			spell->timer.SetTimer(spell->spell->GetSpellData()->duration1*100);
		else
			spell->timer.SetTimer(spell->spell->GetSpellData()->duration1*100);
		AddActiveSpell(spell);
	}

	// if the caster is a player and the spell is a tradeskill spell check for a tradeskill event
	if (client && spell->spell->GetSpellData()->spell_book_type == SPELL_BOOK_TYPE_TRADESKILL) {
		spell->resisted = (spell->caster->DetermineHit(target ? target : spell->caster, DAMAGE_PACKET_TYPE_SPELL_DAMAGE, 255, 0, true, spell) == DAMAGE_PACKET_RESULT_RESIST);
		client->GetCurrentZone()->GetTradeskillMgr()->CheckTradeskillEvent(client, spell->resisted ? 0 : spell->spell->GetSpellData()->icon);
	}


	if (spell->spell->GetSpellData()->friendly_spell && zone->GetSpawnByID(spell->initial_target))
		spell->caster->CheckProcs(PROC_TYPE_BENEFICIAL, zone->GetSpawnByID(spell->initial_target));
	// Check HO's
	if (client && !in_heroic_opp) {
		HeroicOP* ho = nullptr;
		Spell* ho_spell = nullptr;
		int32 ho_target = 0;
		HeroicOPEncounter encounter = GetHeroicOPEncounter(client);

		MSoloHO.writelock(__FUNCTION__, __LINE__);
		MGroupHO.writelock(__FUNCTION__, __LINE__);
		map<Client*, HeroicOP*>::iterator soloItr = m_soloHO.find(client);
		if (soloItr != m_soloHO.end()) {
			ho = soloItr->second;
			bool match = false;
			LogWrite(SPELL__DEBUG, 0, "HO", "target = %u", ho->GetTarget());
			int32 hit_target = 0;
			for (int32 id : spell->GetTargets()) {
				LogWrite(SPELL__DEBUG, 0, "HO", "Target ID: %u", id);
				if (spell->spell->GetSpellData()->friendly_spell || encounter.Contains(ho->GetTarget(), id)) {
					match = true;
					hit_target = id;
					LogWrite(SPELL__DEBUG, 0, "HO", "match found");
					break;
				}
			}
			
			if(match && !spell->spell)
					LogWrite(SPELL__ERROR, 0, "HO", "%s: spell->spell is nullptr", client->GetPlayer()->GetName());
			else if (match && spell->spell && ho->UpdateHeroicOP(spell->spell->GetSpellIconHeroicOp())) {
				ClientPacketFunctions::SendHeroicOPUpdate(client, ho);
				if (ho->GetComplete() > 0) {
					if(!ho->GetWheel())
							LogWrite(SPELL__ERROR, 0, "HO", "%s: Wheel is inactive (nullptr) cannot check for invalid spell", client->GetPlayer()->GetName());
					else
					{
						ho_spell = master_spell_list.GetSpell(ho->GetWheel()->spell_id, 1);
						ho_target = encounter.FinishTarget(ho->GetTarget(), hit_target);
						if (!ho_spell)
							LogWrite(SPELL__ERROR, 0, "HO", "%s: Invalid spell for a HO, spell id = %u", client->GetPlayer()->GetName(), ho->GetWheel()->spell_id);

						safe_delete(ho);
						m_soloHO.erase(soloItr);
					}
				}
			}
		}
		else if (client->GetPlayer()->GetGroupMemberInfo()) {
			map<int32, HeroicOP*>::iterator groupItr = m_groupHO.find(client->GetPlayer()->GetGroupMemberInfo()->group_id);
			if (groupItr != m_groupHO.end()) {
				ho = groupItr->second;
				int32 group_id = client->GetPlayer()->GetGroupMemberInfo()->group_id;
				int32 first_target = spell->GetPrimaryTargetID();
				if (((first_target != 0xFFFFFFFF && encounter.Contains(ho->GetTarget(), first_target)) || spell->spell->GetSpellData()->friendly_spell)
					&& ho->UpdateHeroicOP(spell->spell->GetSpellIconHeroicOp())) {

					world.GetGroupManager()->GroupLock(__FUNCTION__, __LINE__);
					deque<GroupMemberInfo*>::iterator itr;
					PlayerGroup* group = world.GetGroupManager()->GetGroup(group_id);
					if (group)
					{
						group->MGroupMembers.readlock(__FUNCTION__, __LINE__);
						deque<GroupMemberInfo*>* members = group->GetMembers();
						for (itr = members->begin(); itr != members->end(); itr++) {
							if ((*itr)->client)
								ClientPacketFunctions::SendHeroicOPUpdate((*itr)->client, ho);
						}
						group->MGroupMembers.releasereadlock(__FUNCTION__, __LINE__);
					}
					world.GetGroupManager()->ReleaseGroupLock(__FUNCTION__, __LINE__);

					if (ho->GetComplete() > 0) {
						ho_spell = master_spell_list.GetSpell(ho->GetWheel()->spell_id, 1);
						ho_target = encounter.FinishTarget(ho->GetTarget(), first_target != 0xFFFFFFFF ? first_target : 0);
						if (!ho_spell)
							LogWrite(SPELL__ERROR, 0, "HO", "Invalid spell for a HO, spell id = %u", ho->GetWheel()->spell_id);

						safe_delete(ho);
						m_groupHO.erase(groupItr);
					}
				}
			}
		}
		MGroupHO.releasewritelock(__FUNCTION__, __LINE__);
		MSoloHO.releasewritelock(__FUNCTION__, __LINE__);

		if (ho_spell && ho_target != 0)
			client->GetCurrentZone()->ProcessSpell(ho_spell, client->GetPlayer(), spell->caster->GetZone()->GetSpawnByID(ho_target), true, false, nullptr, 0, true);

	}

	if (spell->spell->GetSpellData()->friendly_spell == 1 && spell->initial_target)
		spell->caster->CheckProcs(PROC_TYPE_BENEFICIAL, spell->caster->GetZone()->GetSpawnByID(spell->initial_target));

	if (!passive) {
		// only a completed cast (landed or resisted) starts recovery: interrupted and failed casts return earlier
		StartRecovery(spell);
		SendFinishedCast(spell, client);
	}

	return true;
}

void SpellProcess::RollHostileSpellHits(LuaSpell* spell) {
	if(!spell || !spell->spell || !spell->caster)
		return;

	ZoneServer* zone = spell->zone ? spell->zone : spell->caster->GetZone();
	if(!zone)
		return;

	SpellData* data = spell->spell->GetSpellData();
	if(data->friendly_spell || data->spell_book_type == SPELL_BOOK_TYPE_TRADESKILL)
		return;

	int32 mode = rule_manager.GetZoneRule(zone->GetZoneID(), R_Spells, HostileSpellResistRoll)->GetInt32();
	bool is_combat_art = (data->type == SPELL_BOOK_TYPE_COMBAT_ART);
	if(mode <= 0)
		return;

	// a spell that deals damage shows its own damage roll; this roll only decides its other effects
	bool damage_type_spell = SpellDealsDamage(spell);
	// rule 1: a combat art that deals damage is decided by its own hit roll (a miss carries none of its effects,
	// Entity::SpellAttack); one with no damage roll (taunt, detaunt, debuff, control) is rolled here
	if(mode == 1 && is_combat_art && damage_type_spell)
		return;

	Entity* caster = spell->caster;
	// SpellAttack sets the damage type later; before cast() only the weapon (combat arts) is known
	int8 damage_type = is_combat_art ? caster->GetPrimaryWeaponType() : DAMAGE_PACKET_DAMAGE_TYPE_MAGIC;
	// spells and control arts (mez, stifle, daze, stun, root, fear, snare) land by the spell table
	// (SpellLandChanceByCon); taunts, detaunts and debuffs land like an attack (the melee con table)
	bool spell_table = !is_combat_art || (lua_interface && lua_interface->SpellScriptAppliesControl(spell->file_name));
	bool was_damage_spell = spell->is_damage_spell;
	std::vector<int32> targets = spell->GetTargets();
	int32 rolled = 0;

	for (int32 id : targets) {
		Spawn* target = zone->GetSpawnByID(id);
		if(!target || !target->IsEntity() || target == caster || !caster->AttackAllowed((Entity*)target))
			continue;

		rolled++;
		int8 hit_result = caster->DetermineHit(target, DAMAGE_PACKET_TYPE_SPELL_DAMAGE, damage_type, 0, spell_table, spell);
		if(hit_result == DAMAGE_PACKET_RESULT_SUCCESSFUL)
			continue;

		caster->CheckEncounterState((Entity*)target);
		if(target->IsNPC())
			((NPC*)target)->AddHate(caster, 5);
		if(!damage_type_spell)
			zone->SendDamagePacket(caster, target, DAMAGE_PACKET_TYPE_SPELL_DAMAGE, hit_result, damage_type, 0, spell->spell->GetName());

		// out of the target list, so no effect reaches it; the damage functions still roll for it
		spell->RemoveTarget(id);
		spell->effect_resisted_targets.push_back(id);
		spell->AddEffectResisted(id);
	}

	if(rolled > 0) {
		spell->effect_rolled = true;
		spell->rolled_targets = targets;
		if(spell->GetTargetCount() == 0)
			spell->resisted = true;
	}

	// DetermineHit flags every spell it rolls as a damage spell, which hides the cast visual of a root that landed
	spell->is_damage_spell = was_damage_spell || spell->resisted;
}

bool SpellProcess::SpellDealsDamage(LuaSpell* spell) {
	int8 spell_type = spell->spell->GetSpellData()->spell_type;
	if(spell_type == SPELL_TYPE_DD || spell_type == SPELL_TYPE_DOT)
		return true;

	return lua_interface && lua_interface->SpellScriptDealsDamage(spell->file_name);
}

bool SpellProcess::SettleHostileSpellRoll(LuaSpell* spell) {
	// a target is affected when its damage roll landed or, for a target that took no damage roll (or a spell that
	// also applies effects), when it did not resist the effects
	bool applied_effects = !spell->effect_flags.none();
	std::vector<int32> affected;
	for (int32 id : spell->rolled_targets) {
		bool effects_landed = spell->HasTarget(id);
		auto damage = spell->damage_rolls.find(id);
		bool landed = (damage == spell->damage_rolls.end()) ? effects_landed : (damage->second || (effects_landed && applied_effects));
		if(landed)
			affected.push_back(id);
	}
	spell->effect_resisted_targets.clear();

	if(affected.empty()) {
		spell->resisted = true;
		return true;
	}

	spell->resisted = false;
	spell->SwapTargets(affected);
	return false;
}

bool SpellProcess::CastProcessedEntityCommand(EntityCommand* entity_command, Client* client, Spawn* target, bool in_heroic_opp) {
	bool ret = false;
	if (entity_command && client) {
		UnlockAllSpells(client);
		client->GetPlayer()->IsCasting(false);
		if (entity_command->cast_time == 0) {
			client->GetPlayer()->GetZone()->CallSpawnScript(target, SPAWN_SCRIPT_CASTED_ON, client->GetPlayer(), entity_command->command.c_str());
			ret = true;
		}
		if (!ret) {
			PacketStruct* packet = configReader.getStruct("WS_FinishCastSpell", client->GetVersion());
			if (packet) {
				packet->setMediumStringByName("spell_name", entity_command->name.c_str());		
				client->QueuePacket(packet->serialize());
				safe_delete(packet);
				SendSpellBookUpdate(client);
				client->GetPlayer()->GetZone()->CallSpawnScript(target, SPAWN_SCRIPT_CASTED_ON, client->GetPlayer(), entity_command->command.c_str());
				ret = true;
			}
		}
		if (ret) {
			EQ2_16BitString command;
			command.data = entity_command->command;
			command.size = entity_command->command.length();
			int32 handler = commands.GetCommandHandler(command.data.c_str());
			if (handler != 0xFFFFFFFF && handler < 999)
				commands.Process(handler, &command, client, target);
		}
	}
	return ret;
}

void SpellProcess::Interrupted(Entity* caster, Spawn* interruptor, int16 error_code, bool cancel, bool from_movement)
{
	if(caster)
	{
		LogWrite(SPELL__DEBUG, 0, "Spell", "'%s' is Interrupting spell of '%s'...", interruptor ? interruptor->GetName() : "unknown", caster->GetName());
		if (from_movement && !cancel && caster->CastsWithoutInterrupts())
			return;

		LuaSpell* spell = GetLuaSpell(caster);

		if (spell && ((from_movement && !spell->spell->GetSpellData()->cast_while_moving) || (!from_movement && spell->spell->GetSpellData()->interruptable) ||
			cancel)) 
		{
			InterruptStruct* interrupt = new InterruptStruct;
			interrupt->interrupted = caster;
			interrupt->spell = spell;
			interrupt->error_code = error_code;
			spell->interrupted = true;
			interrupt_list.Add(interrupt);

			Client* client = 0;
			if(interruptor && interruptor->IsPlayer())
			{
				client = ((Player*)interruptor)->GetClient();
				if(client) {
					client->Message(CHANNEL_SPELLS_OTHER, "You interrupt %s's ability to cast!", caster->GetName());
				}
			}
			
		}
	}
}

void SpellProcess::RemoveSpellTimersFromSpawn(Spawn* spawn, bool remove_all, bool delete_recast, bool call_expire_function, bool lock_spell_process){
	if(lock_spell_process)
		MSpellProcess.lock_shared();

	int32 i = 0;
	DropCastTimersOf(spawn);
	if(spawn->IsEntity()) {
		std::lock_guard<std::mutex> guard(casting_without_timer_mutex);
		casting_without_timer.erase((Entity*)spawn);
	}
	if(remove_all && spawn->IsEntity()) {
		std::lock_guard<std::mutex> guard(recovering_until_mutex);
		recovering_until.erase((Entity*)spawn);
	}
	if(remove_all){				
		LuaSpell* spell = 0;
		MutexList<LuaSpell*>::iterator itr = active_spells.begin();
		while(itr.Next()){
			spell = itr->value;
			
			if (!spell || !spell->spell || !spell->spell->GetSpellData())
				continue;
			
			if (spell->spell->GetSpellData()->persist_through_death)
				continue;
			
			if(spell->caster == spawn && call_expire_function){
				DeleteCasterSpell(spell, "expired", remove_all, nullptr, false, lock_spell_process);
				continue;
			}

			bool foundMatch = false;
			
			if(spawn != spell->caster) {
				for (int32 id : spell->GetTargets()) {
					if (spawn->GetID() == id){
						foundMatch = true;
						break;
					}
				}
			}
			if(foundMatch) {
				if (spawn->IsEntity())
					((Entity*)spawn)->RemoveSpellEffect(spell);
				RemoveTargetFromSpell(spell, spawn, remove_all);
			}
		}
		if(recast_timers.size() > 0 && delete_recast){			
			RecastTimer* recast_timer = 0;
			MutexList<RecastTimer*>::iterator itr = recast_timers.begin();
			while(itr.Next()){
				recast_timer = itr->value;
				if(recast_timer && recast_timer->caster == spawn){
					safe_delete(recast_timer->timer);
					recast_timers.Remove(recast_timer, true, TIMER_FREE_DELAY_MS);
				}
			}
		}
		// the remove() functions run above can start a cast by the spawn that is leaving (FrozenManacles.lua
		// casts Ensnare); it would finish after the spawn and its client are gone
		DropCastTimersOf(spawn);

		if(spell_que.size() > 0 && spawn->IsEntity()){
			spell_que.erase((Entity*)spawn);
		}
		if(interrupt_list.size() > 0){			
			InterruptStruct* interrupt = 0;
			MutexList<InterruptStruct*>::iterator itr = interrupt_list.begin();
			while(itr.Next()){
				interrupt = itr->value;
				if(interrupt && interrupt->interrupted == spawn){
					interrupt_list.Remove(interrupt, true);
				}
			}
		}
	}
	
	if(lock_spell_process)
		MSpellProcess.unlock_shared();
}

void SpellProcess::DropCastTimersOf(Spawn* spawn) {
	if(cast_timers.size() == 0)
		return;

	MutexList<CastTimer*>::iterator itr = cast_timers.begin();
	while(itr.Next()){
		CastTimer* cast_timer = itr->value;
		if(cast_timer && cast_timer->spell && cast_timer->spell->caster == spawn){
			// the cast never ran (cast() comes when the timer ends), so nothing else uses its Lua state; the LuaSpell
			// itself stays, an interrupt still reads it
			lua_interface->RemoveCurrentSpell(cast_timer->spell->state, cast_timer->spell, true, false, true);
			cast_timer->spell->caster = 0;
			cast_timer->delete_timer = true;
			cast_timer->spell = nullptr;
		}
	}
}

bool SpellProcess::IsFriendlyGroupAOE(SpellData* data) {
	if (!data || !data->friendly_spell)
		return false;

	return data->target_type == SPELL_TARGET_GROUP_AE || data->target_type == SPELL_TARGET_RAID_AE ||
		data->spell_type == SPELL_TYPE_ALLGROUPTARGETS;
}

void SpellProcess::GetSpellTargets(LuaSpell* luaspell) 
{
	if (luaspell && luaspell->spell && luaspell->caster &&
		(luaspell->spell->GetSpellData()->max_aoe_targets == 0 || IsFriendlyGroupAOE(luaspell->spell->GetSpellData()))) 
	{
		int8 target_type = luaspell->spell->GetSpellData()->target_type;
		int8 spell_type = luaspell->spell->GetSpellData()->spell_type;
		Spawn* caster = luaspell->caster;
		Spawn* target = caster->GetZone()->GetSpawnByID(luaspell->initial_target);
		SpellData* data = luaspell->spell->GetSpellData();
		bool implied = false;
		Spawn* secondary_target = nullptr;
		
		//implied target check -- only use this for players
		if (target && (target_type == SPELL_TARGET_ENEMY || target_type == SPELL_TARGET_ENEMY_CORPSE || target_type == SPELL_TARGET_GROUP_CORPSE || target_type == SPELL_TARGET_OTHER_GROUP_AE))
		{
			if (caster->IsPlayer() && target->HasTarget())
			{
				secondary_target = target->GetTarget();
					// check if spell is friendly
					if (data->friendly_spell) {
						//if target is NPC (and not a bot) on friendly spell, check to see if target is friendly
						if (target->IsNPC() && !((Entity*)target)->GetInfoStruct()->get_friendly_target_npc() && !target->IsBot()) {
							if (!target->IsPet() || (target->IsPet() && ((NPC*)target)->GetOwner() && ((NPC*)target)->GetOwner()->IsNPC())) {
								if (secondary_target && secondary_target->IsPlayer()) {
									target = secondary_target;
									luaspell->initial_target = target->GetID();
									luaspell->initial_target_char_id = (target && target->IsPlayer()) ? ((Player*)target)->GetCharacterID() : 0;
									AddLuaSpellTarget(luaspell, target->GetID());
								}
								else if (secondary_target && secondary_target->IsPet() && ((NPC*)secondary_target)->GetOwner() && ((NPC*)secondary_target)->GetOwner()->IsPlayer())
									implied = true;
							}
							else if (target->IsPet() && ((Entity*)target)->GetOwner() && ((Entity*)target)->GetOwner()->IsPlayer())
							{
								luaspell->initial_target = target->GetID();
								luaspell->initial_target_char_id = (target && target->IsPlayer()) ? ((Player*)target)->GetCharacterID() : 0;
								AddLuaSpellTarget(luaspell, target->GetID());
							}
						}
					}   // if spell is not friendly
					else {   // check if there is an implied target for this non-friendly spell
						if (target->IsPlayer() || (target->IsPet() && ((NPC*)target)->GetOwner() && ((NPC*)target)->GetOwner()->IsPlayer())) {
							if (secondary_target && secondary_target->IsNPC()) {
								if (!secondary_target->IsPet() || (secondary_target->IsPet() && ((NPC*)secondary_target)->GetOwner() && ((NPC*)secondary_target)->GetOwner()->IsNPC())) {
									implied = true;
								}
							}
							else if (target->IsPlayer() && ((Entity*)caster)->AttackAllowed((Entity*)target))
							{
								secondary_target = target;
								implied = true;
								luaspell->initial_target = target->GetID();
								luaspell->initial_target_char_id = (target && target->IsPlayer()) ? ((Player*)target)->GetCharacterID() : 0;
								AddLuaSpellTarget(luaspell, target->GetID());
								if(target_type == SPELL_TARGET_OTHER_GROUP_AE)
									GetPlayerGroupTargets((Player*)target, caster, luaspell);

							}
							else if (secondary_target && target->IsPlayer() && ((Entity*)caster)->AttackAllowed((Entity*)secondary_target))
							{
								implied = true;
								luaspell->initial_target = secondary_target->GetID();
								luaspell->initial_target_char_id = (secondary_target && secondary_target->IsPlayer()) ? ((Player*)secondary_target)->GetCharacterID() : 0;
								AddLuaSpellTarget(luaspell, secondary_target->GetID());
								if(target_type == SPELL_TARGET_OTHER_GROUP_AE)
									GetPlayerGroupTargets((Player*)secondary_target, caster, luaspell);
							}
							else if(target->IsNPC() && ((Entity*)caster)->AttackAllowed((Entity*)target)) {
								// caster is NPC and potentially in a spawn group with other NPCs
								AddNPCGroupOrSelfTarget(luaspell, target);
							}
						}
						else if (target_type == SPELL_TARGET_OTHER_GROUP_AE && target->IsNPC() && ((Entity*)caster)->AttackAllowed((Entity*)target)) {
							// An NPC already fighting someone: the spell takes its whole encounter, as it does out of combat.
							AddNPCGroupOrSelfTarget(luaspell, target);
						}
					} // end friendly spell check
			}
			else if (caster->IsPlayer()) {
				if (data->friendly_spell) {
					if (target->IsNPC() && !target->IsBot()) {
						if (!((Entity*)target)->GetInfoStruct()->get_friendly_target_npc() && (!target->IsPet() || (target->IsPet() && ((NPC*)target)->GetOwner() && ((NPC*)target)->GetOwner()->IsNPC()))) {
							target = caster;
							luaspell->initial_target = caster->GetID();
							luaspell->initial_target_char_id = (caster && caster->IsPlayer()) ? ((Player*)caster)->GetCharacterID() : 0;
						}
					}
				}
				else
				{
					if (target->IsPlayer() && ((Entity*)caster)->AttackAllowed((Entity*)target)) {
						luaspell->initial_target = target->GetID();
						luaspell->initial_target_char_id = (target && target->IsPlayer()) ? ((Player*)target)->GetCharacterID() : 0;
						AddLuaSpellTarget(luaspell, target->GetID());
					}
					else if(target->IsNPC() && ((Entity*)caster)->AttackAllowed((Entity*)target)) {
						// caster is NPC and potentially in a spawn group with other NPCs
						AddNPCGroupOrSelfTarget(luaspell, target);
					}
				}
			}
		}
		else if (target_type == SPELL_TARGET_GROUP_AE || spell_type == SPELL_TYPE_ALLGROUPTARGETS || target_type == SPELL_TARGET_RAID_AE) {

			// player handling
			if (target)
			{
				if (data->icon_backdrop == 316 || data->icon_backdrop == 312) // using TARGET backdrop icon
				{
					// PLAYER LOGIC:
					if ((data->friendly_spell && (target->IsPlayer() && luaspell->caster->IsPlayer() && target != luaspell->caster && ((Player*)target)->GetGroupMemberInfo() != NULL && ((Player*)luaspell->caster)->GetGroupMemberInfo() != NULL
						&& ((Player*)target)->GetGroupMemberInfo()->group_id == ((Player*)luaspell->caster)->GetGroupMemberInfo()->group_id))
						|| (!data->friendly_spell && (target->IsPlayer() && luaspell->caster->IsPlayer() && target != luaspell->caster && ((Player*)target)->GetGroupMemberInfo() != NULL)))
					{
						GetPlayerGroupTargets((Player*)target, caster, luaspell, true, false);
					}
					// a member of another group of the caster's raid: that member alone, added with the single targets below
					else if (data->friendly_spell && target_type == SPELL_TARGET_RAID_AE && data->icon_backdrop == 316 && target != caster
						&& target->IsPlayer() && caster->IsPlayer() && IsInCasterGroupOrRaid(caster, target))
					{
					}

					// NPC LOGIC:
					else if (target->IsNPC())
					{
						// Check to see if the npc is a spawn group by getting the group and checikng if valid
						vector<Spawn*>* group = ((NPC*)target)->GetSpawnGroup();
						if (group) 
						{
							vector<Spawn*>::iterator itr;

							// iterate through spawn group members
							for (itr = group->begin(); itr != group->end(); itr++) 
							{
								Spawn* group_member = *itr;

								// if NPC group member is (still) an NPC (wtf?) and is alive, send the NPC group member back as a successful target of non-friendly spell group_member->Alive()
								if (group_member->GetZone() == caster->GetZone() && 
								group_member->IsNPC() && (data->friendly_spell || ((Entity*)caster)->AttackAllowed((Entity*)group_member)) && group_member->Alive() && !((Entity*)group_member)->IsAOEImmune() && (!((Entity*)group_member)->IsMezzed() || group_member == target))
									AddLuaSpellTarget(luaspell, group_member->GetID());

								// note: this should generate some hate towards the caster
							}
						} // end is spawngroup
						else if(data->friendly_spell || ((Entity*)caster)->AttackAllowed((Entity*)target))
							AddLuaSpellTarget(luaspell, target->GetID()); // return single target NPC for non-friendly spell
					}
					else if(data->friendly_spell)
					{
						// add self
						target = NULL;
						AddSelfAndPet(luaspell, caster);

						luaspell->initial_target = caster->GetID();
						luaspell->initial_target_char_id = (caster && caster->IsPlayer()) ? ((Player*)caster)->GetCharacterID() : 0;
					}
					else if(target && target->IsPlayer())
					{
						if(!GetPlayerGroupTargets((Player*)target, caster, luaspell, true, false) && ((Entity*)caster)->AttackAllowed((Entity*)target))
							AddSelfAndPet(luaspell, target);
					}
				}
				else // default self cast for group/raid AE
				{
					if(caster->IsPlayer())
						GetPlayerGroupTargets((Player*)caster, caster, luaspell, true);
					target = caster;
					luaspell->initial_target = caster->GetID();
					luaspell->initial_target_char_id = (caster && caster->IsPlayer()) ? ((Player*)caster)->GetCharacterID() : 0;
				}
				// spell target versus self cast
			}
			else  if (data->icon_backdrop != 316) // default self cast for group/raid AE and not using TARGET backdrop icon
			{
				target = caster;
				luaspell->initial_target = caster->GetID();
				luaspell->initial_target_char_id = (caster && caster->IsPlayer()) ? ((Player*)caster)->GetCharacterID() : 0;
			}
		}
		else if (target_type == SPELL_TARGET_SELF){
			target = caster;
			luaspell->initial_target = caster->GetID();
			luaspell->initial_target_char_id = (caster && caster->IsPlayer()) ? ((Player*)caster)->GetCharacterID() : 0;
		}

		//if using implied target, target = the implied target
		if (implied)
		{
			target = secondary_target;
			luaspell->initial_target = secondary_target->GetID();
			luaspell->initial_target_char_id = (secondary_target && secondary_target->IsPlayer()) ? ((Player*)secondary_target)->GetCharacterID() : 0;
		}

		// Group AE type                            NOTE: Add support for RAID AE to affect raid members once raids have been completed
		if (target_type == SPELL_TARGET_GROUP_AE || spell_type == SPELL_TYPE_ALLGROUPTARGETS || target_type == SPELL_TARGET_RAID_AE) 
		{
			if (data->icon_backdrop == 316) // single target in a group/raid
			{
				if (target)
					AddLuaSpellTarget(luaspell, target->GetID(), false);
			}
			// is friendly
			else if (data->friendly_spell) 
			{
				// caster is an Entity
				if (caster->IsPlayer()) 
				{
					// entity caster is in a player group
					if (((Entity*)caster)->GetGroupMemberInfo()) 
					{
						int32 caster_group_id = ((Entity*)caster)->GetGroupMemberInfo()->group_id;
						world.GetGroupManager()->GroupLock(__FUNCTION__, __LINE__);

						// get group members
						PlayerGroup* group = world.GetGroupManager()->GetGroup(caster_group_id);
						if (group)
						{
							group->MGroupMembers.readlock(__FUNCTION__, __LINE__);
							deque<GroupMemberInfo*>* members = group->GetMembers();
							deque<GroupMemberInfo*>::iterator itr;

							// iterate through list of group members
							for (itr = members->begin(); itr != members->end(); itr++)
							{

								// get group member player info
								Entity* group_member = (*itr)->member;
								
								if(!group_member){
									continue;
								}

								LogWrite(SPELL__DEBUG, 0, "Player", "%s is group member for spell %s", group_member->GetName(), luaspell->spell->GetName());
								// if the group member is in the casters zone, and is alive
								
								if( group_member->Alive())
								{
									if(group_member->GetZone() != caster->GetZone())
									{
										SpellProcess::AddSelfAndPetToCharTargets(luaspell, group_member);		
									}
									else if (group_member->GetZone() == luaspell->caster->GetZone()) {
										AddLuaSpellTarget(luaspell, group_member->GetID(), false);
										if (group_member->HasPet()) {
											Entity* pet = group_member->GetPet();
											if (!pet)
												pet = group_member->GetCharmedPet();
											if (pet)
												AddLuaSpellTarget(luaspell, pet->GetID(), false);
												
											LogWrite(SPELL__DEBUG, 0, "Player", "%s added a pet %s (%u) for spell %s", group_member->GetName(), pet ? pet->GetName() : "", pet ? pet->GetID() : 0, luaspell->spell->GetName());
										}
									}
								}
							}
							group->MGroupMembers.releasereadlock(__FUNCTION__, __LINE__);
						}

						// raid-wide: the alive members of the raid's other groups within the spell's radius (else range), with their pets
						if (group && target_type == SPELL_TARGET_RAID_AE)
						{
							std::vector<int32> raid_groups;
							group->GetRaidGroups(&raid_groups);
							float max_distance = data->radius > 0.0f ? data->radius : data->range;

							for (int32 raid_group_id : raid_groups)
							{
								if (raid_group_id == caster_group_id)
									continue;

								PlayerGroup* raid_group = world.GetGroupManager()->GetGroup(raid_group_id);
								if (!raid_group)
									continue;

								raid_group->MGroupMembers.readlock(__FUNCTION__, __LINE__);
								deque<GroupMemberInfo*>* raid_members = raid_group->GetMembers();
								for (GroupMemberInfo* raid_gmi : *raid_members)
								{
									Entity* raid_member = raid_gmi ? raid_gmi->member : nullptr;
									if (!raid_member || !raid_member->Alive() || raid_member->GetZone() != caster->GetZone())
										continue;

									if (max_distance > 0.0f && caster->GetDistance(raid_member) > max_distance)
										continue;

									AddLuaSpellTarget(luaspell, raid_member->GetID(), false);
									Entity* pet = raid_member->GetPet();
									if (!pet)
										pet = raid_member->GetCharmedPet();
									if (pet)
										AddLuaSpellTarget(luaspell, pet->GetID(), false);
								}
								raid_group->MGroupMembers.releasereadlock(__FUNCTION__, __LINE__);
							}
						}

						world.GetGroupManager()->ReleaseGroupLock(__FUNCTION__, __LINE__);
					}
					else
						AddSelfAndPet(luaspell, caster); // else caster is not in a group, thus alone
				}
				else if (caster->IsNPC()) // caster is NOT a player
				{
					// caster is NPC and in a spawn group with other NPCs check FRIENDLY
					vector<Spawn*>* group = ((NPC*)caster)->GetSpawnGroup();
					if (group) 
					{
						vector<Spawn*>::iterator itr;

						for (itr = group->begin(); itr != group->end(); itr++) 
						{
							Spawn* group_member = *itr;

							if (group_member->IsNPC() && group_member->Alive()){
								AddLuaSpellTarget(luaspell, group_member->GetID(), false);
								if (((Entity*)group_member)->HasPet()){
									Entity* pet = ((Entity*)group_member)->GetPet();
									if (pet)
										AddLuaSpellTarget(luaspell, pet->GetID(), false);
									pet = ((Entity*)group_member)->GetCharmedPet();
									if (pet)
										AddLuaSpellTarget(luaspell, pet->GetID(), false);
								}
							}
						}
					}
					else
						AddSelfAndPet(luaspell, caster);

					safe_delete(group);
				} // end is npc
			} // end is friendly
		} // end is Group AE

		else if (target_type == SPELL_TARGET_SELF && caster)
			AddLuaSpellTarget(luaspell, caster->GetID(), false); // if spell is SELF, return caster

		else if (target_type == SPELL_TARGET_CASTER_PET && caster && caster->IsEntity() && ((Entity*)caster)->HasPet()) {
			AddSelfAndPet(luaspell, caster, true);
		}

		else if (target_type == SPELL_TARGET_ENEMY && target && target->Alive()) // if target is enemy, and is alive
		{
			// if friendly spell
			if (data->friendly_spell > 0) 
			{
				// if caster is a player
				if (caster->IsPlayer()) 
				{
					// if spell can affect raid, only group members or is a group spell
					if (data->can_effect_raid > 0 || data->affect_only_group_members > 0 || data->group_spell > 0) 
					{
						// if caster is in a group, and target is a player and targeted player is a group member
						if (((Player*)caster)->GetGroupMemberInfo() && (target->IsPlayer() || target->IsBot() || target->IsPet())
							&& (((Player*)caster)->IsGroupMember((Entity*)target) || (data->can_effect_raid > 0 && data->affect_only_group_members == 0 && IsInCasterGroupOrRaid(caster, target))))
							AddLuaSpellTarget(luaspell, target->GetID(), false); // return the target
						else
							AddLuaSpellTarget(luaspell, caster->GetID(), false); // else return the caster
					}
					else if (target->IsPlayer() || target->IsBot() || (target->IsNPC() && ((Entity*)target)->GetInfoStruct()->get_friendly_target_npc())) // else it is not raid, group only or group spell
						AddLuaSpellTarget(luaspell, target->GetID(), false); // return target for single spell
					else if ((luaspell->HasNoTargets()) || (!target->IsPet() || (((Entity*)target)->GetOwner() && !((Entity*)target)->GetOwner()->IsPlayer()))) 
						AddLuaSpellTarget(luaspell, caster->GetID(), false); // and if no target, cast on self
				}
				else if (caster->IsNPC()) // caster is an NPC
				{
					// if NPC's spell can affect raid, only group members or is a group spell
					if (data->can_effect_raid > 0 || data->affect_only_group_members > 0 || data->group_spell > 0) 
					{
						if (caster->IsBot() && (target->IsBot() || target->IsPlayer())) {
							GroupMemberInfo* gmi = ((Entity*)caster)->GetGroupMemberInfo();
							if (gmi && target->IsEntity() && world.GetGroupManager()->IsInGroup(gmi->group_id, (Entity*)target)) {
								AddLuaSpellTarget(luaspell, target->GetID(), false); // return the target
							}
							else
								AddSelfAndPet(luaspell, caster);
						}
						// if NPC caster is in a group, and target is a player and targeted player is a group member
						else if (((NPC*)caster)->HasSpawnGroup() && target->IsNPC() && ((NPC*)caster)->IsInSpawnGroup((NPC*)target))
							AddLuaSpellTarget(luaspell, target->GetID(), false); // return the target
						else
							AddSelfAndPet(luaspell, caster);
					}
					else if (target->IsNPC())
						AddLuaSpellTarget(luaspell, target->GetID(), false); // return target for single spell
					else {
						if (caster->IsBot() && (target->IsBot() || target->IsPlayer()))
							AddLuaSpellTarget(luaspell, target->GetID(), false);
						else
							AddLuaSpellTarget(luaspell, caster->GetID(), false); // and if no target, cast on self
					}
				} // end is player
			} // end is friendly

			else if (target && (data->group_spell > 0 || data->icon_backdrop == 312)) // is not friendly, but is a group spell, icon_backdrop 312 is green (encounter AE)
			{
				// target is non-player
				if (target->IsNPC())
				{
					// Check to see if the npc is a spawn group by getting the group and checikng if valid
					vector<Spawn*>* group = ((NPC*)target)->GetSpawnGroup();
					if (group) 
					{
						vector<Spawn*>::iterator itr;

						// iterate through spawn group members
						for (itr = group->begin(); itr != group->end(); itr++) 
						{
							Spawn* group_member = *itr;

							// if NPC group member is (still) an NPC (wtf?) and is alive, send the NPC group member back as a successful target of non-friendly spell group_member->Alive()
							if (group_member->GetZone() == caster->GetZone() && 
							group_member->IsNPC() && group_member->Alive() && ((Entity*)caster)->AttackAllowed((Entity*)group_member) && !((Entity*)group_member)->IsAOEImmune() && (!((Entity*)group_member)->IsMezzed() || group_member == target))
								AddLuaSpellTarget(luaspell, group_member->GetID(), false);

							// note: this should generate some hate towards the caster
						}
					} // end is spawngroup
					else
						AddLuaSpellTarget(luaspell, target->GetID(), false); // return single target NPC for non-friendly spell

					safe_delete(group);
				} // end is NPC

				else if (target->IsPlayer() && caster->IsNPC()) // the NPC is casting on a player
				{
					// player is in a group
					if (((Player*)target)->GetGroupMemberInfo()) 
					{
						world.GetGroupManager()->GroupLock(__FUNCTION__, __LINE__);

						deque<GroupMemberInfo*>::iterator itr;
						PlayerGroup* group = world.GetGroupManager()->GetGroup(((Player*)target)->GetGroupMemberInfo()->group_id);
						if (group)
						{
							group->MGroupMembers.readlock(__FUNCTION__, __LINE__);
							deque<GroupMemberInfo*>* members = group->GetMembers();
							
							// iterate through players group members
							for (itr = members->begin(); itr != members->end(); itr++)
							{
								Entity* group_member = (*itr)->member;

								// if the group member is in the same zone as caster, and group member is alive, and group member is within distance
								if (group_member && group_member->GetZone() == caster->GetZone() && group_member->Alive() && caster->GetDistance(group_member) <= data->range
									&& (group_member == target || !group_member->IsAOEImmune()))
									AddLuaSpellTarget(luaspell, group_member->GetID(), false); // add as target
							}
							group->MGroupMembers.releasereadlock(__FUNCTION__, __LINE__);
						}

						world.GetGroupManager()->ReleaseGroupLock(__FUNCTION__, __LINE__);
					}
					else
						AddLuaSpellTarget(luaspell, target->GetID(), false); // player not in group
				} // end is caster player or npc
			}
			else if (target)
				AddLuaSpellTarget(luaspell, target->GetID(), false); // is not friendly nor a group spell
		}
		//Rez spells
		else if(target && target_type == SPELL_TARGET_ENEMY_CORPSE){
			//is friendly
			if(data->friendly_spell){
				//target is player
				if(target->IsPlayer()){
					AddLuaSpellTarget(luaspell, target->GetID(), false);
				}
			}
		}
		else if(target_type == SPELL_TARGET_GROUP_CORPSE){
			//is friendly
			if(data->friendly_spell){
				//target is player
				if(target && target->IsPlayer()){
					//if target has group
					if(((Player*)target)->GetGroupMemberInfo()) {
						world.GetGroupManager()->GroupLock(__FUNCTION__, __LINE__);

						deque<GroupMemberInfo*>::iterator itr;
						PlayerGroup* group = world.GetGroupManager()->GetGroup(((Player*)target)->GetGroupMemberInfo()->group_id);
						
						if (group)
						{
							group->MGroupMembers.readlock(__FUNCTION__, __LINE__);
							deque<GroupMemberInfo*>* members = group->GetMembers();
							
							Entity* group_member = 0;
							for (itr = members->begin(); itr != members->end(); itr++) {
								group_member = (*itr)->member;
								//Check if group member is in the same zone in range of the spell and dead
								if (group_member && group_member->GetZone() == target->GetZone() && !group_member->Alive() && target->GetDistance(group_member) <= data->radius) {
									AddLuaSpellTarget(luaspell, group_member->GetID(), false);
								}
							}
							group->MGroupMembers.releasereadlock(__FUNCTION__, __LINE__);
						}

						world.GetGroupManager()->ReleaseGroupLock(__FUNCTION__, __LINE__);
					}
					else
						AddLuaSpellTarget(luaspell, target->GetID(), false);
				}
			}
		}
	}

	if (luaspell && luaspell->GetTargetCount() > 20)
		LogWrite(SPELL__WARNING, 0, "Spell", "Warning in %s: Size of targets array is %u", __FUNCTION__, luaspell->GetTargetCount());
}

bool SpellProcess::GetPlayerGroupTargets(Player* target, Spawn* caster, LuaSpell* luaspell, bool bypassSpellChecks, bool bypassRangeChecks)
{
	if (bypassSpellChecks || luaspell->spell->GetSpellData()->group_spell > 0 || luaspell->spell->GetSpellData()->icon_backdrop == 312)
	{
		if (((Player*)target)->GetGroupMemberInfo())
		{
			PlayerGroup* group = world.GetGroupManager()->GetGroup(((Player*)target)->GetGroupMemberInfo()->group_id);
			if (group)
			{
				group->MGroupMembers.readlock(__FUNCTION__, __LINE__);
				deque<GroupMemberInfo*>* members = group->GetMembers();
				deque<GroupMemberInfo*>::iterator itr;
				GroupMemberInfo* info = 0;

				for (itr = members->begin(); itr != members->end(); itr++) {
					info = *itr;
					if (info == ((Player*)target)->GetGroupMemberInfo())
						continue;
					else if (info && info->client &&
						info->client->GetPlayer()->GetZone() == ((Player*)target)->GetZone() && info->client->GetPlayer()->Alive()
						&& (bypassRangeChecks || luaspell->spell->GetSpellData()->range == 0 || (luaspell->spell->GetSpellData()->range > 0 && caster->GetDistance((Entity*)info->client->GetPlayer()) <= luaspell->spell->GetSpellData()->range)))
					{
						AddSelfAndPet(luaspell, info->client->GetPlayer());
					}
				}
				group->MGroupMembers.releasereadlock(__FUNCTION__, __LINE__);

				return true;
			}
		}
	}

	return false;
}

bool SpellProcess::IsGroupCorpseAOE(SpellData* data) {
	return data && data->friendly_spell && data->target_type == SPELL_TARGET_GROUP_CORPSE && data->max_aoe_targets > 0;
}

void SpellProcess::GetDeadGroupTargets(Player* caster, LuaSpell* luaspell) {
	if (!caster || !luaspell || !luaspell->spell || !caster->GetGroupMemberInfo())
		return;

	SpellData* data = luaspell->spell->GetSpellData();
	float reach = data->radius > 0 ? data->radius : data->range;

	PlayerGroup* group = world.GetGroupManager()->GetGroup(caster->GetGroupMemberInfo()->group_id);
	if (!group)
		return;

	group->MGroupMembers.readlock(__FUNCTION__, __LINE__);
	deque<GroupMemberInfo*>* members = group->GetMembers();
	for (GroupMemberInfo* info : *members) {
		if (luaspell->GetTargetCount() >= data->max_aoe_targets)
			break;

		if (!info || !info->client || info == caster->GetGroupMemberInfo())
			continue;

		Player* member = info->client->GetPlayer();
		if (!member || member->GetZone() != caster->GetZone() || member->Alive())
			continue;

		if (reach > 0 && caster->GetDistance(member) > reach)
			continue;

		if (info->client->GetCurrentRez()->active)
			continue;

		AddLuaSpellTarget(luaspell, member->GetID(), false);
	}
	group->MGroupMembers.releasereadlock(__FUNCTION__, __LINE__);
}

void SpellProcess::GetSpellTargetsTrueAOE(LuaSpell* luaspell) {
	// friendly group and raid spells take their targets from GetSpellTargets: the area search below picks hostile spawns
	if (luaspell && luaspell->spell && IsFriendlyGroupAOE(luaspell->spell->GetSpellData()))
		return;

	if (luaspell && luaspell->caster && luaspell->spell && luaspell->spell->GetSpellData()->max_aoe_targets > 0) {
		SpellData* data = luaspell->spell->GetSpellData();
		if(IsGroupCorpseAOE(data)) {
			if(luaspell->caster->IsPlayer())
				GetDeadGroupTargets((Player*)luaspell->caster, luaspell);
		}
		else if(luaspell->caster->IsPlayer() && data->friendly_spell && data->target_type == SPELL_TARGET_OTHER_GROUP_AE) {
			// a friendly spell on a group: the targeted player (else the caster) and that player's group in range
			Spawn* direct_target = luaspell->initial_target ? luaspell->caster->GetZone()->GetSpawnByID(luaspell->initial_target) : nullptr;
			Player* group_of = (direct_target && direct_target->IsPlayer()) ? (Player*)direct_target : (Player*)luaspell->caster;
			luaspell->initial_target = group_of->GetID();
			luaspell->initial_target_char_id = group_of->GetCharacterID();
			AddSelfAndPet(luaspell, group_of);
			GetPlayerGroupTargets(group_of, luaspell->caster, luaspell, true, false);
		}
		else if(luaspell->caster->IsPlayer() && data->friendly_spell && data->affect_only_group_members) {
			GetPlayerGroupTargets((Player*)luaspell->caster, luaspell->caster, luaspell);
		}
		else {
			if (luaspell->caster->HasTarget() && luaspell->caster->GetTarget() != luaspell->caster){
				//Check if the caster has an implied target
				if (luaspell->caster->GetDistance(luaspell->caster->GetTarget()) <= luaspell->spell->GetSpellData()->radius)
				{
					luaspell->initial_target = luaspell->caster->GetTarget()->GetID();
					luaspell->initial_target_char_id = (luaspell->caster->GetTarget() && luaspell->caster->GetTarget()->IsPlayer()) ? ((Player*)luaspell->caster->GetTarget())->GetCharacterID() : 0;
				}
			}
			int32 ignore_target = 0;
			// the direct target is always hit, even when the area search finds nothing else
			Spawn* direct_target = luaspell->initial_target ? luaspell->caster->GetZone()->GetSpawnByID(luaspell->initial_target) : nullptr;
			if (direct_target && direct_target != luaspell->caster && direct_target->IsEntity() && luaspell->caster->AttackAllowed((Entity*)direct_target)) {
				AddLuaSpellTarget(luaspell, direct_target->GetID(), false);
				ignore_target = direct_target->GetID();
			}

			std::vector<std::pair<int32, float>> spawns = luaspell->caster->GetZone()->GetAttackableSpawnsByDistance(luaspell->caster, luaspell->spell->GetSpellData()->radius);
			for (const auto& pair : spawns) {
				if (luaspell->GetTargetCount() >= luaspell->spell->GetSpellData()->max_aoe_targets)
					break;

				int32 target_id = pair.first;
				Spawn* spawn = luaspell->caster->GetZone()->GetSpawnByID(target_id);
				if(!spawn) {
					LogWrite(SPELL__ERROR, 0, "Spell", "Error: Spell target is NULL!  SpellProcess::ProcessSpell for Spell '%s' target id %u", (luaspell->spell != nullptr) ? luaspell->spell->GetName() : "Unknown", target_id);
					continue;
				}
				//If we have already added this spawn, check the next spawn in the list
				if (spawn->GetID() == ignore_target || !spawn->IsEntity() || !luaspell->caster->AttackAllowed((Entity*)spawn))
					continue;

				//If this spawn is immune to aoe, continue
				if (((Entity*)spawn)->IsAOEImmune() || ((Entity*)spawn)->IsMezzed())
					continue;

				AddLuaSpellTarget(luaspell, spawn->GetID(), false);
			}
		}
	}
	if (luaspell->GetTargetCount() > 20)
		LogWrite(SPELL__DEBUG, 0, "Spell", "Warning in  SpellProcess::GetSpellTargetsTrueAOE Size of targets array is %u", luaspell->GetTargetCount());
}

void SpellProcess::AddSpellScriptTimer(SpellScriptTimer* timer) {
	MSpellScriptTimers.writelock(__FUNCTION__, __LINE__);
	m_spellScriptList.push_back(timer);
	MSpellScriptTimers.releasewritelock(__FUNCTION__, __LINE__);
}

void SpellProcess::RemoveSpellScriptTimer(SpellScriptTimer* timer, bool locked) {
	if (m_spellScriptList.size() == 0)
		return;

	vector<SpellScriptTimer*>::iterator itr;
	if(!locked)
		MSpellScriptTimers.writelock(__FUNCTION__, __LINE__);
	for (itr = m_spellScriptList.begin(); itr != m_spellScriptList.end(); itr++) {
		if ((*itr) == timer) {
			SpellScriptTimer* timer = *itr;
			if ((*itr) && (*itr)->deleteWhenDone && lua_interface) {
				lua_interface->AddPendingSpellDelete(timer->spell);
			}
			m_spellScriptList.erase(itr);
			safe_delete(timer);
			break;
		}
	}

	if(!locked)
		MSpellScriptTimers.releasewritelock(__FUNCTION__, __LINE__);
}

void SpellProcess::RemoveSpellScriptTimerBySpell(LuaSpell* spell, bool clearPendingDeletes) {
	vector<SpellScriptTimer*>::iterator itr;
	MSpellScriptTimers.writelock(__FUNCTION__, __LINE__);
	if (lua_interface && clearPendingDeletes)
		lua_interface->DeletePendingSpell(spell);

	if (m_spellScriptList.size() == 0)
	{
		MSpellScriptTimers.releasewritelock(__FUNCTION__, __LINE__);
		return;
	}

	for (itr = m_spellScriptList.begin(); itr != m_spellScriptList.end(); ) {
		if ((*itr)->spell == spell)
		{
			vector<SpellScriptTimer*>::iterator cur = itr;
			SpellScriptTimer* timer = *itr;
			m_spellScriptList.erase(cur);
			safe_delete(timer);
			break;
		}
		else
			itr++;
	}
	MSpellScriptTimers.releasewritelock(__FUNCTION__, __LINE__);
}

void SpellProcess::CheckSpellScriptTimers() {
	vector<SpellScriptTimer*>::iterator itr;
	vector<SpellScriptTimer*> temp_list;
	
	MSpellScriptTimers.writelock(__FUNCTION__, __LINE__);
	for (itr = m_spellScriptList.begin(); itr != m_spellScriptList.end(); itr++) {
		if (Timer::GetCurrentTime2() >= (*itr)->time) {
			temp_list.push_back((*itr));
			ProcessSpell((*itr)->spell, false, (*itr)->customFunction.c_str(), (*itr));
		}
	}

	for (itr = temp_list.begin(); itr != temp_list.end(); itr++) {
		RemoveSpellScriptTimer(*itr, true);
	}
	MSpellScriptTimers.releasewritelock(__FUNCTION__, __LINE__);
}

bool SpellProcess::SpellScriptTimersHasSpell(LuaSpell* spell) {
	bool ret = false;
	vector<SpellScriptTimer*>::iterator itr;

	MSpellScriptTimers.readlock(__FUNCTION__, __LINE__);
	for (itr = m_spellScriptList.begin(); itr != m_spellScriptList.end(); itr++) {
		SpellScriptTimer* timer = *itr;
		if (timer && timer->spell == spell) {
			ret = true;
			break;
		}
	}
	MSpellScriptTimers.releasereadlock(__FUNCTION__, __LINE__);

	return ret;
}

std::string SpellProcess::SpellScriptTimerCustomFunction(LuaSpell* spell) {
	bool ret = false;
	std::string val = string("");
	vector<SpellScriptTimer*>::iterator itr;

	MSpellScriptTimers.readlock(__FUNCTION__, __LINE__);
	for (itr = m_spellScriptList.begin(); itr != m_spellScriptList.end(); itr++) {
		SpellScriptTimer* timer = *itr;
		if (timer && timer->spell == spell) {
			val = string(timer->customFunction);
			break;
		}
	}
	MSpellScriptTimers.releasereadlock(__FUNCTION__, __LINE__);

	return val;
}

void SpellProcess::ClearSpellScriptTimerList() {
	vector<SpellScriptTimer*>::iterator itr;
	MSpellScriptTimers.writelock(__FUNCTION__, __LINE__);

	for(itr = m_spellScriptList.begin(); itr != m_spellScriptList.end(); itr++) {
		if ((*itr) && (*itr)->deleteWhenDone && lua_interface)
			lua_interface->AddPendingSpellDelete((*itr)->spell);

		safe_delete((*itr));
	}

	m_spellScriptList.clear();
	MSpellScriptTimers.releasewritelock(__FUNCTION__, __LINE__);
}

void SpellProcess::RemoveTargetFromSpell(LuaSpell* spell, Spawn* target, bool removeCaster){
	if (!spell || !target)
		return;
	
	LogWrite(SPELL__DEBUG, 0, "Spell", "%s RemoveTargetFromSpell %s (%u).", spell->spell ? spell->spell->GetName() : "INACTIVE_SPELL", target->GetName(), target->GetID());
	MRemoveTargetList.writelock(__FUNCTION__, __LINE__);

	if(removeCaster && spell->caster && spell->caster == target)
		spell->caster = nullptr;

	if (!remove_target_list[spell])
		remove_target_list[spell] = new vector<int32>;
	remove_target_list[spell]->push_back(target->GetID());
	
	MRemoveTargetList.releasewritelock(__FUNCTION__, __LINE__);
}

void SpellProcess::ClearRemoveTargets(LuaSpell* spell){
	if (!spell)
		return;

	MRemoveTargetList.writelock(__FUNCTION__, __LINE__);
	auto it = remove_target_list.find(spell);
	if (it != remove_target_list.end()) {
		safe_delete(it->second);
		remove_target_list.erase(it);
	}
	MRemoveTargetList.releasewritelock(__FUNCTION__, __LINE__);
}

void SpellProcess::CheckRemoveTargetFromSpell(LuaSpell* spell, bool allow_delete, bool removing_all_spells){
	if (!spell)
		return;

	MRemoveTargetList.writelock(__FUNCTION__, __LINE__);
	if (remove_target_list.size() > 0){
		vector<Spawn*> spawnsToRemove;
		vector<int32>::iterator remove_target_itr;
		vector<int32>::iterator target_itr;
		vector<int32>* remove_targets = 0;
		Spawn* remove_spawn = 0;
		bool should_delete = false;
		bool dropped_lock = false;
		bool targets_empty = false;
		auto it = remove_target_list.find(spell);
		if (it != remove_target_list.end()) {
			remove_targets = it->second;
			if (remove_targets){
				for (remove_target_itr = remove_targets->begin(); remove_target_itr != remove_targets->end(); remove_target_itr++){
					remove_spawn = spell->zone->GetSpawnByID((*remove_target_itr));
					if (remove_spawn) {
						bool found_target = false;
						if(remove_spawn->IsPlayer())
						{
							spell->RemoveCharIDTarget(((Player*)remove_spawn)->GetCharacterID());
						}
						for (int32 id : spell->GetTargets()) {
							if (remove_spawn->GetID() == id) {
								found_target = true;
								
								spell->RemoveTarget(id);
								LogWrite(SPELL__DEBUG, 0, "Spell", "SpellProcess::CheckRemoveTargetFromSpell Spell: %s, Spawn: %s (%u).", spell->spell->GetName(), remove_spawn->GetName(), remove_spawn->GetID());
								if(remove_spawn && std::find(spawnsToRemove.begin(), spawnsToRemove.end(), remove_spawn) == spawnsToRemove.end())
									spawnsToRemove.push_back(remove_spawn);
								break;
							}
						}
						targets_empty = (spell->HasNoTargets() && spell->HasNoCharIDTargets());
						if (targets_empty && allow_delete) {
							should_delete = true;
							break;
						}
						else if(remove_spawn && std::find(spawnsToRemove.begin(), spawnsToRemove.end(), remove_spawn) == spawnsToRemove.end()) {
							spawnsToRemove.push_back(remove_spawn);
						}
					}
				}
			}
		}
		
		remove_target_list.erase(spell);
		if (remove_targets)
			remove_targets->clear();
		safe_delete(remove_targets);
		MRemoveTargetList.releasewritelock(__FUNCTION__, __LINE__);
		for(int s=0;s<spawnsToRemove.size();s++) {
			Spawn* target = spawnsToRemove.at(s);
			if(target) {
				bool not_last_itr = (s != spawnsToRemove.size() - 1);
				lua_interface->RemoveSpawnFromSpell(spell, target);
				if(targets_empty && allow_delete) {
					lua_interface->RemoveSpell(spell, true, false, !target->Alive() ? "target_dead" : "target_removed", false, not_last_itr, target);
				}
				else
					lua_interface->RemoveSpell(spell, true, false, !target->Alive() ? "target_dead" : "target_removed", false, true, target);
			}
		}

		if (should_delete)
			DeleteCasterSpell(spell, "purged");
	}
	else {
		MRemoveTargetList.releasewritelock(__FUNCTION__, __LINE__);
	}
}

bool SpellProcess::AddHO(Client* client, HeroicOP* ho) {
	bool ret = true;

	if (client && ho) {
		MSoloHO.writelock(__FUNCTION__, __LINE__);
		if (m_soloHO.count(client) > 0) {
			if (m_soloHO[client]->GetWheel()) {
				ret = false;
			}
			else {
				safe_delete(m_soloHO[client]);
				m_soloHO[client] = ho;
			}
		}
		else
			m_soloHO[client] = ho;
		MSoloHO.releasewritelock(__FUNCTION__, __LINE__);
	}

	return ret;
}

bool SpellProcess::AddHO(int32 group_id, HeroicOP* ho) {
	bool ret = true;

	if (group_id > 0 && ho) {
		MGroupHO.writelock(__FUNCTION__, __LINE__);
		if (m_groupHO.count(group_id) > 0) {
			if (m_groupHO[group_id]->GetWheel()) {
				ret = false;
			}
			else {
				safe_delete(m_groupHO[group_id]);
				m_groupHO[group_id] = ho;
			}
		}
		else
			m_groupHO[group_id] = ho;
		MGroupHO.releasewritelock(__FUNCTION__, __LINE__);
	}

	return ret;
}

void SpellProcess::RemoveClientHO(Client* client) {
	// Check solo HO's
	MSoloHO.writelock(__FUNCTION__, __LINE__);
	map<Client*, HeroicOP*>::iterator itr = m_soloHO.find(client);
	if (itr != m_soloHO.end()) {
		HeroicOP* op = itr->second;
		op->SetComplete(1);
		ClientPacketFunctions::SendHeroicOPUpdate(client, itr->second);
		m_soloHO.erase(itr);
		safe_delete(op);
	}
	MSoloHO.releasewritelock(__FUNCTION__, __LINE__);
}

bool SpellProcess::HeroicOPEncounter::Contains(int32 ho_target, int32 spawn_id) const {
	if (spawn_id == 0)
		return false;
	if (spawn_id == ho_target)
		return true;

	return ho_target == target && member_ids.count(spawn_id) > 0;
}

int32 SpellProcess::HeroicOPEncounter::FinishTarget(int32 ho_target, int32 hit_target) const {
	if (ho_target != target || target_alive || hit_target == 0)
		return ho_target;

	return hit_target;
}

SpellProcess::HeroicOPEncounter SpellProcess::GetHeroicOPEncounter(Client* client) {
	HeroicOPEncounter encounter;
	if (!client || !client->GetPlayer())
		return encounter;

	MSoloHO.readlock(__FUNCTION__, __LINE__);
	map<Client*, HeroicOP*>::iterator soloItr = m_soloHO.find(client);
	if (soloItr != m_soloHO.end())
		encounter.target = soloItr->second->GetTarget();
	MSoloHO.releasereadlock(__FUNCTION__, __LINE__);

	GroupMemberInfo* gmi = client->GetPlayer()->GetGroupMemberInfo();
	if (encounter.target == 0 && gmi) {
		MGroupHO.readlock(__FUNCTION__, __LINE__);
		map<int32, HeroicOP*>::iterator groupItr = m_groupHO.find(gmi->group_id);
		if (groupItr != m_groupHO.end())
			encounter.target = groupItr->second->GetTarget();
		MGroupHO.releasereadlock(__FUNCTION__, __LINE__);
	}

	ZoneServer* zone = client->GetPlayer()->GetZone();
	Spawn* ho_spawn = (encounter.target != 0 && zone) ? zone->GetSpawnByID(encounter.target) : nullptr;
	if (!ho_spawn)
		return encounter;

	encounter.target_alive = ho_spawn->Alive();
	if (!ho_spawn->IsNPC())
		return encounter;

	vector<Spawn*>* group = ho_spawn->GetSpawnGroup();
	if (group) {
		for (Spawn* member : *group) {
			if (member && member->IsNPC() && member->Alive())
				encounter.member_ids.insert(member->GetID());
		}
		safe_delete(group);
	}

	return encounter;
}

void SpellProcess::RetargetHOs(int32 old_target, int32 new_target) {
	MSoloHO.writelock(__FUNCTION__, __LINE__);
	for (map<Client*, HeroicOP*>::iterator itr = m_soloHO.begin(); itr != m_soloHO.end(); itr++) {
		if (itr->second->GetTarget() == old_target) {
			itr->second->SetTarget(new_target);
			ClientPacketFunctions::SendHeroicOPUpdate(itr->first, itr->second);
		}
	}
	MSoloHO.releasewritelock(__FUNCTION__, __LINE__);

	MGroupHO.writelock(__FUNCTION__, __LINE__);
	for (map<int32, HeroicOP*>::iterator itr = m_groupHO.begin(); itr != m_groupHO.end(); itr++) {
		if (itr->second->GetTarget() != old_target)
			continue;

		itr->second->SetTarget(new_target);
		world.GetGroupManager()->GroupLock(__FUNCTION__, __LINE__);
		PlayerGroup* group = world.GetGroupManager()->GetGroup(itr->first);
		if (group) {
			group->MGroupMembers.readlock(__FUNCTION__, __LINE__);
			deque<GroupMemberInfo*>* members = group->GetMembers();
			for (GroupMemberInfo* gmi : *members) {
				if (gmi && gmi->client)
					ClientPacketFunctions::SendHeroicOPUpdate(gmi->client, itr->second);
			}
			group->MGroupMembers.releasereadlock(__FUNCTION__, __LINE__);
		}
		world.GetGroupManager()->ReleaseGroupLock(__FUNCTION__, __LINE__);
	}
	MGroupHO.releasewritelock(__FUNCTION__, __LINE__);
}

/// The living, attackable NPC of a dead NPC's encounter that its heroic opportunities move to, or 0.
static int32 GetHeroicOPNextTarget(Spawn* dead) {
	if (!dead || !dead->IsNPC())
		return 0;

	Spawn* next = dead->IsSpawnGroupMembersAlive(dead, true);
	if (!next || !next->GetAttackable())
		return 0;

	return next->GetID();
}

void SpellProcess::KillHOBySpawnID(int32 spawn_id, Spawn* dead) {
	int32 next_target = GetHeroicOPNextTarget(dead);
	if (next_target != 0) {
		RetargetHOs(spawn_id, next_target);
		return;
	}

	// Check solo HO's
	MSoloHO.writelock(__FUNCTION__, __LINE__);
	map<Client*, HeroicOP*>::iterator itr = m_soloHO.begin();
	map<Client*, HeroicOP*>::iterator delete_itr;
	while (itr != m_soloHO.end()) {
		if (itr->second->GetTarget() == spawn_id) {
			itr->second->SetComplete(1);
			ClientPacketFunctions::SendHeroicOPUpdate(itr->first, itr->second);
			delete_itr = itr;
			safe_delete(itr->second);
			itr++;
			m_soloHO.erase(delete_itr);
		}
		else
			itr++;
	}
	MSoloHO.releasewritelock(__FUNCTION__, __LINE__);

	// Check Group HO's
	MGroupHO.writelock(__FUNCTION__, __LINE__);
	map<int32, HeroicOP*>::iterator itr2 = m_groupHO.begin();
	map<int32, HeroicOP*>::iterator delete_itr2;
	while (itr2 != m_groupHO.end()) {
		if (itr2->second->GetTarget() == spawn_id) {
			itr2->second->SetComplete(1);

			world.GetGroupManager()->GroupLock(__FUNCTION__ , __LINE__);
			deque<GroupMemberInfo*>::iterator itr3;
			PlayerGroup* group = world.GetGroupManager()->GetGroup(itr2->first);
			if (group)
			{
				group->MGroupMembers.readlock(__FUNCTION__, __LINE__);
				deque<GroupMemberInfo*>* members = group->GetMembers();
				for (itr3 = members->begin(); itr3 != members->end(); itr3++) {
					if ((*itr3)->client)
						ClientPacketFunctions::SendHeroicOPUpdate((*itr3)->client, itr2->second);
				}
				group->MGroupMembers.releasereadlock(__FUNCTION__, __LINE__);
			}
			world.GetGroupManager()->ReleaseGroupLock(__FUNCTION__, __LINE__);

			delete_itr2 = itr2;
			safe_delete(itr2->second);
			itr2++;
			m_groupHO.erase(delete_itr2);
		}
		else
			itr2++;
	}
	MGroupHO.releasewritelock(__FUNCTION__, __LINE__);
}

void SpellProcess::AddSpellCancel(LuaSpell* spell){
	MSpellCancelList.writelock(__FUNCTION__, __LINE__);
	SpellCancelList.push_back(spell);
	MSpellCancelList.releasewritelock(__FUNCTION__, __LINE__);
}

bool SpellProcess::IsSpellCancelQueued(LuaSpell* spell) {
	MSpellCancelList.readlock(__FUNCTION__, __LINE__);
	bool queued = std::find(SpellCancelList.begin(), SpellCancelList.end(), spell) != SpellCancelList.end();
	MSpellCancelList.releasereadlock(__FUNCTION__, __LINE__);
	return queued;
}

void SpellProcess::DeleteSpell(LuaSpell* spell, bool remove_from_queue)
{
	if (remove_from_queue)
		RemoveSpellFromQueue(spell->spell, spell->caster);
	
	// a copied spell is freed with the LuaSpell (~LuaSpell), which DeleteActiveSpell keeps for a while
	for (int32 id : spell->GetTargets()) {
		Spawn* target = spell->zone->GetSpawnByID(id);
		if (!target || !target->IsEntity())
			continue;

		spell->RemoveTarget(target->GetID());
		lua_interface->RemoveSpawnFromSpell(spell, target);
	}
	
	lua_interface->SetLuaUserDataStale(spell);
	
	DeleteActiveSpell(spell);
}

void SpellProcess::SpellCannotStack(ZoneServer* zone, Client* client, Entity* caster, LuaSpell* lua_spell, LuaSpell* conflictSpell)
{
	LogWrite(SPELL__DEBUG, 1, "Spell", "%s cannot stack spell %s, conflicts with %s.", caster->GetName(), lua_spell->spell->GetName(), conflictSpell->spell->GetName());
	RefuseCast(zone, client, caster, lua_spell->spell, SPELL_ERROR_TAKE_EFFECT_MOREPOWERFUL);
	lua_spell->caster->GetZone()->GetSpellProcess()->RemoveSpellScriptTimerBySpell(lua_spell);
	DeleteSpell(lua_spell);
}

void SpellProcess::AddActiveSpell(LuaSpell* spell)
{
	// a deleted spell is freed 10 s after DeleteActiveSpell; listed again, Process() would read it after that
	if(spell->deleted) {
		LogWrite(SPELL__WARNING, 0, "Spell", "Not adding %s back to the active spells: it was deleted during its cast.",
				 spell->spell ? spell->spell->GetName() : "(no spell)");
		return;
	}

	if(!active_spells.count(spell))
		active_spells.Add(spell);
}

void SpellProcess::AddSelfAndPet(LuaSpell* spell, Spawn* self, bool onlyPet)
{
	if(!onlyPet)
		AddLuaSpellTarget(spell, self->GetID(), false);
	
	if(self->IsEntity() && ((Entity*)self)->HasPet() && ((Entity*)self)->GetPet())
		AddLuaSpellTarget(spell, ((Entity*)self)->GetPet()->GetID(), false);
	if(self->IsEntity() && ((Entity*)self)->HasPet() && ((Entity*)self)->GetCharmedPet())
		AddLuaSpellTarget(spell, ((Entity*)self)->GetCharmedPet()->GetID(), false);
	if(!onlyPet && self->IsEntity() && ((Entity*)self)->IsPet() && ((Entity*)self)->GetOwner())
		AddLuaSpellTarget(spell, ((Entity*)self)->GetOwner()->GetID(), false);
}

void SpellProcess::AddSelfAndPetToCharTargets(LuaSpell* spell, Spawn* caster, bool onlyPet)
{
	if(!caster->IsPlayer())
		return;
	
	Player* player = ((Player*)caster);
	int32 charID = player->GetCharacterID();
	
	if(player->HasPet() && player->GetPet())
		spell->AddCharIDTarget(charID, player->GetPet()->GetPetType());
	if(player->HasPet() && player->GetCharmedPet())
		spell->AddCharIDTarget(charID, player->GetPet()->GetPetType());
	if(!onlyPet)
		spell->AddCharIDTarget(charID, 0x00);
}

void SpellProcess::DeleteActiveSpell(LuaSpell* spell, bool skipRemoveCurrent) {	
	spell->deleted = true;
	lua_interface->SetLuaUserDataStale(spell);
	if(spell->zone) {
		for (int32 id : spell->GetTargets()) {
			Spawn* target = spell->zone->GetSpawnByID(id);
			if(target)
				lua_interface->RemoveSpawnFromSpell(spell, target);
		}

		// a ward holder that left the target list (a group member out of range) still holds the ward
		for (int32 id : spell->TakeWardHolders()) {
			Spawn* holder = spell->zone->GetSpawnByID(id);
			if(holder && holder->IsEntity())
				((Entity*)holder)->RemoveWard(spell);
		}
	}
	if	(spell->caster) {
		((Entity*)spell->caster)->RemoveMaintainedSpell(spell);
	}
	if(!skipRemoveCurrent) {
		lua_interface->RemoveCurrentSpell(spell->state, spell, true);
		lua_interface->DeletePendingSpell(spell);
	}
	// RemoveSpawnFromSpell above queued its targets for removal; the spell leaves the list that would process them
	ClearRemoveTargets(spell);
	active_spells.Remove(spell, true, 10000);
}

bool SpellProcess::AddLuaSpellTarget(LuaSpell* lua_spell, int32 id, bool lock_spell_targets) {
	bool ret = false;
	
	if(lua_spell->HasTarget(id)) {
		ret = true;
	}
	else if(!lua_spell->HasTarget(id)) {
		lua_spell->AddTarget(id);
		ret = true;
	}

	if(lua_spell->zone) {
		Spawn* target = lua_spell->zone->GetSpawnByID(id);
		if(target && target->IsPlayer()){
			lua_spell->AddCharIDTarget(((Player*)target)->GetCharacterID(), 0);
			if (((Entity*)target)->HasPet()){	
				Entity* pet = ((Entity*)target)->GetPet();
				if (pet)
					lua_spell->AddCharIDTarget(((Player*)target)->GetCharacterID(), PET_TYPE_COMBAT);
				pet = ((Entity*)target)->GetCharmedPet();
				if (pet)
					lua_spell->AddCharIDTarget(((Player*)target)->GetCharacterID(), PET_TYPE_CHARMED);
			}
		}
	}
	return ret;
}

void SpellProcess::AddNPCGroupOrSelfTarget(LuaSpell* luaspell, Spawn* target) {
	if(!target->IsNPC())
		return;
	
	int8 target_type = luaspell->spell->GetSpellData()->target_type;
	Spawn* caster = luaspell->caster;
	vector<Spawn*>* group = ((NPC*)target)->GetSpawnGroup();
	if (target_type == SPELL_TARGET_OTHER_GROUP_AE && group) 
	{
		vector<Spawn*>::iterator itr;

		for (itr = group->begin(); itr != group->end(); itr++) 
		{
			Spawn* group_member = *itr;

			if (group_member->IsNPC() && group_member->Alive() && ((Entity*)caster)->AttackAllowed(((Entity*)group_member))){
				AddLuaSpellTarget(luaspell, group_member->GetID(), false);
				if (((Entity*)group_member)->HasPet()){
					Entity* pet = ((Entity*)group_member)->GetPet();
					if (pet)
						AddLuaSpellTarget(luaspell, pet->GetID(), false);
					pet = ((Entity*)group_member)->GetCharmedPet();
					if (pet)
						AddLuaSpellTarget(luaspell, pet->GetID(), false);
				}
			}
		}
	}
	else
		AddLuaSpellTarget(luaspell, target->GetID());

	safe_delete(group);
}

void SpellProcess::ReplaceEffectTokens(std::string& message, Spawn* in_caster, Spawn* in_target) {
	std::string caster = in_caster ? std::string(in_caster->GetName()) : "Unknown";
	std::string target = in_target ? std::string(in_target->GetName()) : "Unknown";
	size_t pos;
	
	if(message.find("%", 0) == std::string::npos)
		return;
	
	// Replace all %C and suppress send
	pos = 0;
	while ((pos = message.find("%C", pos)) != std::string::npos) {
		message.replace(pos, 2, caster);
		pos += caster.length();
	}

	// Replace all %c (no suppression)
	pos = 0;
	while ((pos = message.find("%c", pos)) != std::string::npos) {
		message.replace(pos, 2, caster);
		pos += caster.length();
	}

	// Replace all %T and suppress send
	pos = 0;
	while ((pos = message.find("%T", pos)) != std::string::npos) {
		message.replace(pos, 2, target);
		pos += target.length();
	}

	// Replace all %t (no suppression)
	pos = 0;
	while ((pos = message.find("%t", pos)) != std::string::npos) {
		message.replace(pos, 2, target);
		pos += target.length();
	}
	
	std::string target_assist = in_target && in_target->GetTarget() ? std::string(in_target->GetTarget()->GetName()) : "Unknown";

	if(target_assist == "Unknown" && target != "Unknown")
		target_assist = target;
	// Replace all %T and suppress send
	pos = 0;
	while ((pos = message.find("%A", pos)) != std::string::npos) {
		message.replace(pos, 2, target_assist);
		pos += target_assist.length();
	}

	// Replace all %t (no suppression)
	pos = 0;
	while ((pos = message.find("%a", pos)) != std::string::npos) {
		message.replace(pos, 2, target_assist);
		pos += target_assist.length();
	}
	
	std::string gender_name = "Unknown";
	std::string gender_oname = "It";
	std::string gender_sname = "It";
	std::string gender_pname = "Its";
	
	if(in_target) {
		if(in_target->GetGender() == 1) {
			gender_name = "Male";
			gender_oname = "Him";
			gender_sname = "He";
			gender_pname = "His";
		}
		else if(in_target->GetGender() == 0) {
			gender_name = "Female";
			gender_oname = "Her";
			gender_sname = "She";
			gender_pname = "Her";
		}
	}
	
	// Replace all %T and suppress send
	pos = 0;
	while ((pos = message.find("%G", pos)) != std::string::npos) {
		message.replace(pos, 2, gender_name);
		pos += gender_name.length();
	}

	// Replace all %t (no suppression)
	pos = 0;
	while ((pos = message.find("%g", pos)) != std::string::npos) {
		message.replace(pos, 2, gender_name);
		pos += gender_name.length();
	}
	
	pos = 0;
	while ((pos = message.find("%O", pos)) != std::string::npos) {
		message.replace(pos, 2, gender_oname);
		pos += gender_oname.length();
	}

	// Replace all %t (no suppression)
	pos = 0;
	while ((pos = message.find("%o", pos)) != std::string::npos) {
		message.replace(pos, 2, gender_oname);
		pos += gender_oname.length();
	}
	
	
	pos = 0;
	while ((pos = message.find("%S", pos)) != std::string::npos) {
		message.replace(pos, 2, gender_sname);
		pos += gender_sname.length();
	}

	// Replace all %t (no suppression)
	pos = 0;
	while ((pos = message.find("%s", pos)) != std::string::npos) {
		message.replace(pos, 2, gender_sname);
		pos += gender_sname.length();
	}
	
	
	pos = 0;
	while ((pos = message.find("%P", pos)) != std::string::npos) {
		message.replace(pos, 2, gender_pname);
		pos += gender_pname.length();
	}

	// Replace all %t (no suppression)
	pos = 0;
	while ((pos = message.find("%p", pos)) != std::string::npos) {
		message.replace(pos, 2, gender_pname);
		pos += gender_pname.length();
	}
	
	std::string raceName = "Unknown";
	if(in_target) {
		const char* raceCaseName = races.GetRaceNameCase(in_target->GetRace());
		if(raceCaseName)
			raceName = std::string(raceCaseName);
	}
	
	
	std::string tell_name = "Unknown";
	if(in_caster && in_caster->IsPlayer()) {
		if(((Player*)in_caster)->GetClient() && ((Player*)in_caster)->GetClient()->GetLastTellName().size() > 0)
			tell_name = ((Player*)in_caster)->GetClient()->GetLastTellName();
	}
	pos = 0;
	while ((pos = message.find("%RT", pos)) != std::string::npos) {
		message.replace(pos, 3, tell_name);
		pos += tell_name.length();
	}
	// Replace all %t (no suppression)
	pos = 0;
	while ((pos = message.find("%rt", pos)) != std::string::npos) {
		message.replace(pos, 3, tell_name);
		pos += tell_name.length();
	}
	
	pos = 0;
	while ((pos = message.find("%R", pos)) != std::string::npos) {
		message.replace(pos, 2, raceName);
		pos += raceName.length();
	}

	// Replace all %t (no suppression)
	pos = 0;
	while ((pos = message.find("%r", pos)) != std::string::npos) {
		message.replace(pos, 2, raceName);
		pos += raceName.length();
	}
	
	
	
	std::string petName = "Unknown";
	if(in_caster && in_caster->IsEntity() && ((Entity*)in_caster)->GetPet()) {
		petName = std::string(((Entity*)in_caster)->GetPet()->GetName());
	}
	
	
	pos = 0;
	while ((pos = message.find("%M", pos)) != std::string::npos) {
		message.replace(pos, 2, petName);
		pos += petName.length();
	}

	// Replace all %t (no suppression)
	pos = 0;
	while ((pos = message.find("%m", pos)) != std::string::npos) {
		message.replace(pos, 2, petName);
		pos += petName.length();
	}
}
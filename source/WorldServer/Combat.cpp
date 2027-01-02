/*
    EQ2Emulator:  Everquest II Server Emulator
    Copyright (C) 2007  EQ2EMulator Development Team (http://www.eq2emulator.net)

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
#include "Combat.h"
#include "client.h"
#include "../common/ConfigReader.h"
#include "classes.h"
#include "../common/debug.h"
#include "../common/Log.h"
#include "zoneserver.h"
#include "Skills.h"
#include "classes.h"
#include "World.h"
#include "LuaInterface.h"
#include "Rules/Rules.h"
#include "SpellProcess.h"
#include "World.h"
#include "Factions.h"
#include <cmath>
#include <algorithm>
#include <math.h>
#include "RaceTypes/RaceTypes.h"

extern Classes classes;
extern ConfigReader configReader;
extern MasterSkillList master_skill_list;
extern RuleManager rule_manager;
extern LuaInterface* lua_interface;
extern World world;
extern MasterFactionList master_faction_list;
extern MasterRaceTypeList race_types_list;

#define PROC_CHAIN_MAX_DEPTH 8
#define PROC_SCRIPT_LOCK_WAIT_MS 1000

// Reads up to count comma separated numbers from a rule string into out; returns how many were read
static int8 ParseRuleFloatList(const char* list, float* out, int8 count) {
	int8 parsed = 0;
	while(list && parsed < count) {
		char* end = nullptr;
		float value = strtof(list, &end);
		if(end == list)
			break;
		out[parsed++] = value;
		list = end;
		while(*list == ',' || *list == ' ')
			list++;
	}
	return parsed;
}

/* ******************************************************************************

DamageSpawn() - Damage equation
MeleeAttack() - Melee auto attacks
RangeAttack() - Range auto attacks
DetermineHit() - ToHit chance as well as defender parry / dodge / block / riposte
CheckInterruptSpell() - Interrupt equations


No mitigation equations yet

****************************************************************************** */

/*			New Combat code				*/

bool Entity::PrimaryWeaponReady() {
	//Can only be ready if no ranged timer
	if (GetPrimaryLastAttackTime() == 0 || (Timer::GetCurrentTime2() >= (GetPrimaryLastAttackTime() + GetPrimaryAttackDelay()))) {
		if (GetRangeLastAttackTime() == 0 || Timer::GetCurrentTime2() >= (GetRangeLastAttackTime() + GetRangeAttackDelay()))
			return true;
	}

	return false;
}

bool Entity::SecondaryWeaponReady() {
	//Can only be ready if no ranged timer
	// if(IsDualWield() && (GetPrimaryLastAttackTime()
	if (IsDualWield() && (GetSecondaryLastAttackTime() == 0 || (Timer::GetCurrentTime2() >= (GetSecondaryLastAttackTime() + GetSecondaryAttackDelay())))) {
		if(GetRangeLastAttackTime() == 0  || Timer::GetCurrentTime2() >= (GetRangeLastAttackTime() + GetRangeAttackDelay()))
			return true;
	}

	return false;
}

bool Entity::RangeWeaponReady() {
	//Ranged can only be ready if no other attack timers are active
	if(GetRangeLastAttackTime() == 0 || (Timer::GetCurrentTime2() >= (GetRangeLastAttackTime() + GetRangeAttackDelay()))) {
		if((GetPrimaryLastAttackTime() == 0 || (Timer::GetCurrentTime2() >= (GetPrimaryLastAttackTime() + GetPrimaryAttackDelay()))) && (GetSecondaryLastAttackTime() == 0  || Timer::GetCurrentTime2() >= (GetSecondaryLastAttackTime() + GetSecondaryAttackDelay()))){
			if(!IsPlayer() || ((Player*)this)->GetRangeAttack()) {
				return true;
			}
		}
	}

	return false;
}

static bool FactionListHas(vector<int32>* factions, int32 faction_id) {
	return factions && std::find(factions->begin(), factions->end(), faction_id) != factions->end();
}

bool Entity::NPCMayHarm(Entity* target) {
	if (!target || target == this)
		return true;

	if (!IsNPC() || !target->IsNPC() || IsBot() || target->IsBot())
		return true;

	Entity* my_owner = GetOwner();
	Entity* target_owner = target->GetOwner();
	if ((my_owner && (my_owner->IsPlayer() || my_owner->IsBot())) || (target_owner && (target_owner->IsPlayer() || target_owner->IsBot())))
		return true;

	// an NPC's own pet fights for its owner
	Entity* me = (my_owner && my_owner->IsNPC()) ? my_owner : this;
	Entity* them = (target_owner && target_owner->IsNPC()) ? target_owner : target;
	if (me == them)
		return false;

	int32 my_faction = me->GetFactionID();
	int32 their_faction = them->GetFactionID();
	if (my_faction > 0 && their_faction > 0 &&
		(FactionListHas(master_faction_list.GetHostileFactions(my_faction), their_faction) ||
		 FactionListHas(master_faction_list.GetHostileFactions(their_faction), my_faction)))
		return true;

	::Brain* brain = ((NPC*)this)->Brain();
	if (brain && (brain->GetHate(target) > 0 || (them != target && brain->GetHate(them) > 0)))
		return true;

	return false;
}

bool Entity::AttackAllowed(Entity* target, float distance, bool range_attack, bool npc_rule) {
	Entity* attacker = this;
	Client* client = 0;
	if(!target || IsMezzedOrStunned()) {
		LogWrite(COMBAT__DEBUG, 3, "AttackAllowed", "Failed to attack: no target, mezzed or stunned");
		return false;
	}
	if (IsPlayer())
		client = ((Player*)this)->GetClient();

	if (IsPet())
		attacker = ((NPC*)this)->GetOwner();
	if (target->IsNPC() && ((NPC*)target)->IsPet()){
		if (((NPC*)target)->GetOwner())
			target = ((NPC*)target)->GetOwner();
	}

	if((IsBot() || (client || (attacker && (attacker->IsPlayer() || attacker->IsBot())))) && !target->IsPlayer() && !target->GetAttackable()) {
		return false;
	}

	if (attacker == target) {
		LogWrite(COMBAT__DEBUG, 3, "AttackAllowed", "Failed to attack: attacker tried to attack himself or his pet.");
		return false;
	}

	if (IsPlayer() && target->GetAttackable() == 0) {
		LogWrite(COMBAT__DEBUG, 3, "AttackAllowed", "Failed to attack: target is not attackable");
		return false;
	}

	if (IsPlayer() && target->IsBot()) {
		LogWrite(COMBAT__DEBUG, 3, "AttackAllowed", "Failed to attack: players are not allowed to attack bots");
		return false;
	}
	
	if (npc_rule && !NPCMayHarm(target)) {
		LogWrite(COMBAT__DEBUG, 3, "AttackAllowed", "Failed to attack: %s may not harm NPC %s (factions not hostile, no fight under way)", GetName(), target->GetName());
		return false;
	}

	if(GetInfoStruct()->get_lockable_encounter() && rule_manager.GetZoneRule(GetZoneID(), R_Combat, LockedEncounterNoAttack)->GetBool()) {
		if(IsNPC() && GetAttackable() == 0 && target->IsNPC()) {
			return true;
		}
		else if(target->IsNPC() && (target->GetLockedNoLoot() == ENCOUNTER_STATE_LOCKED || target->GetLockedNoLoot() == ENCOUNTER_STATE_OVERMATCHED) && 
			!attacker->IsEngagedBySpawnID(target->GetID())) {
			return false;
		}
		else if(IsNPC() && (GetLockedNoLoot() == ENCOUNTER_STATE_LOCKED || GetLockedNoLoot() == ENCOUNTER_STATE_OVERMATCHED) && 
			!target->IsEngagedBySpawnID(GetID())) {
			return false;
		}
	}
	
	if(attacker->IsNPC() && target->IsNPC() && attacker->GetFactionID() > 10 && attacker->GetFactionID() == target->GetFactionID()) {
		return false;
	}

	if (attacker->IsPlayer() && target->IsPlayer())
	{
		bool pvp_allowed = rule_manager.GetZoneRule(GetZoneID(), R_PVP, AllowPVP)->GetBool();
		int32 pvp_type = rule_manager.GetZoneRule(GetZoneID(), R_PVP, PVPType)->GetInt32();
		if (!pvp_allowed) {
			LogWrite(COMBAT__DEBUG, 3, "AttackAllowed", "Failed to attack: pvp is not allowed");
			return false;
		}
		else
		{
			sint32 pvpLevelRange = rule_manager.GetZoneRule(GetZoneID(), R_PVP, LevelRange)->GetSInt32();
			int32 attackerLevel = attacker->GetLevel();
			int32 defenderLevel = target->GetLevel();
			if ((sint32)abs((sint32)attackerLevel - (sint32)defenderLevel) > pvpLevelRange)
			{
				LogWrite(COMBAT__DEBUG, 3, "AttackAllowed", "Failed to attack: pvp range of %i exceeded abs(%i-%i).", pvpLevelRange, attackerLevel, defenderLevel);
				return false;
			}
			switch(pvp_type) {
				// 0 = FFA, skip these checks
				case 1: {
					if(((Player*)attacker)->GetPVPAlignment() == ((Player*)target)->GetPVPAlignment())
						return false;
					break;
				}
				case 2: {
					if(attacker->GetInfoStruct()->get_alignment() == target->GetInfoStruct()->get_alignment())
						return false;
					break;
				}
			}
		}
	}

	if (target->GetHP() <= 0) {
		LogWrite(COMBAT__DEBUG, 3, "AttackAllowed", "Failed to attack: target is dead");
		return false;
	}

	if(range_attack && distance != 0) {
		Item* weapon = 0;
		Item* ammo = 0;
		if(attacker->IsPlayer()) {
				weapon = ((Player*)attacker)->GetEquipmentList()->GetItem(EQ2_RANGE_SLOT);
				ammo = GetAmmoFromSlot(true, true);
		}
		if(weapon && weapon->IsRanged() && ammo && ammo->IsAmmo() && ammo->IsThrown()) {
			// Distance is less then min weapon range
			if(distance < weapon->ranged_info->range_low) {
				if (client)
					client->SimpleMessage(CHANNEL_GENERAL_COMBAT, "Your target is too close! Move back!");
				LogWrite(COMBAT__DEBUG, 3, "AttackAllowed", "Failed to attack: range attack, target to close");
				return false;
			}
			// Distance is greater then max weapon range
			if  (distance > (weapon->ranged_info->range_high + ammo->thrown_info->range)) {
				if (client)
					client->SimpleMessage(CHANNEL_GENERAL_COMBAT, "Your target is too far away! Move closer!");
				LogWrite(COMBAT__DEBUG, 3, "AttackAllowed", "Failed to attack: range attack, target is to far");
				return false;
			}
		}
	}
	else if (distance != 0) {
		if(distance >= rule_manager.GetZoneRule(GetZoneID(), R_Combat, MaxCombatRange)->GetFloat()) {
			LogWrite(COMBAT__DEBUG, 3, "AttackAllowed", "Failed to attack: distance is beyond melee range");
			return false;
		}
	}
	
	if((target->IsPrivateSpawn() && !target->AllowedAccess(this)) || (IsPrivateSpawn() && AllowedAccess(target))) {
			LogWrite(COMBAT__DEBUG, 3, "AttackAllowed", "Access to spawn disallowed.");
		return false;
	}
	
	return true;
}

Item* Entity::GetAmmoFromSlot(bool is_ammo, bool is_thrown) {
	Item* ammo = GetEquipmentList()->GetItem(EQ2_AMMO_SLOT);
	if(ammo && ammo->IsBag() && IsPlayer()) {
		Item* ammo_bag = ammo;
		vector<Item*>* items = ((Player*)this)->GetPlayerItemList()->GetItemsInBag(ammo_bag);
		
		vector<Item*>::iterator itr;
		int16 i = 0;
		Item* tmp_bag_item = 0;
		for (itr = items->begin(); itr != items->end(); itr++) {
			tmp_bag_item = *itr;
			if (tmp_bag_item) {
				if(is_ammo && !tmp_bag_item->IsAmmo())
					continue;
				if(is_thrown && !tmp_bag_item->IsThrown())
					continue;
				ammo = tmp_bag_item;
				break;
			}
		}
	}
	
	if(ammo && is_ammo && !ammo->IsAmmo())
		ammo = nullptr;
	if(ammo && is_thrown && !ammo->IsThrown())
		ammo = nullptr;
	
	return ammo;
}

void Entity::MeleeAttack(Spawn* victim, float distance, bool primary, bool multi_attack) {
	if(!victim)
		return;

	// an auto-attack swing ends a feign
	if (IsFeignDown())
		BreakFeign();

	int8 damage_type = 0;
	int32 min_damage = 0;
	int32 max_damage = 0;
	if(primary) {
		damage_type = GetPrimaryWeaponType();
		min_damage = GetPrimaryWeaponMinDamage();
		max_damage = GetPrimaryWeaponMaxDamage();
	}
	else {
		damage_type = GetSecondaryWeaponType();
		min_damage = GetSecondaryWeaponMinDamage();
		max_damage = GetSecondaryWeaponMaxDamage();
	}
	if (IsStealthed() || IsInvis())
		CancelAllStealth();
	
	int8 hit_result = DetermineHit(victim, DAMAGE_PACKET_TYPE_SIMPLE_DAMAGE, damage_type, 0, false);
	
	if(victim->IsEntity()) {
		CheckEncounterState((Entity*)victim);
	}
	
	CheckProcs(PROC_TYPE_PHYSICAL_ATTEMPT, victim);
	
	if(hit_result == DAMAGE_PACKET_RESULT_SUCCESSFUL){		
		/*if(GetAdventureClass() == MONK){
			max_damage*=3;
			crit_chance = GetLevel()/4+5;
		}
		else if(GetAdventureClass() == BRUISER){
			min_damage = GetLevel();
			max_damage*=3;
			crit_chance = GetLevel()/3+5;
		}
		if(rand()%100 <=crit_chance){
			max_damage*= 2;
			DamageSpawn((Entity*)victim, DAMAGE_PACKET_TYPE_SIMPLE_CRIT_DMG, damage_type, min_damage, max_damage, 0);
		}
		else*/
			DamageSpawn((Entity*)victim, DAMAGE_PACKET_TYPE_SIMPLE_DAMAGE, damage_type, min_damage, max_damage, 0, 0, false, false, false, false, nullptr, false, true);
			if (!multi_attack) {
				CheckProcs(PROC_TYPE_OFFENSIVE, victim);
				CheckProcs(PROC_TYPE_PHYSICAL_OFFENSIVE, victim);
			}
	}
	else{

		GetZone()->SendDamagePacket(this, victim, DAMAGE_PACKET_TYPE_SIMPLE_DAMAGE, hit_result, damage_type, 0, 0);
		if(hit_result == DAMAGE_PACKET_RESULT_RIPOSTE && victim->IsEntity())
			((Entity*)victim)->MeleeAttack(this, distance, true);
	}

	//Multi Attack roll
	if(!multi_attack){
		float multi_attack = info_struct.get_multi_attack();
		if(multi_attack > 0){
			float chance = multi_attack;
			if (multi_attack > 100){
				int8 automatic_multi = (int8)floor((float)(multi_attack / 100));
				chance = (multi_attack - (floor((float) ((multi_attack / 100) * 100))));
				while(automatic_multi > 0){
					MeleeAttack(victim, 100, primary, true);
					automatic_multi--;
				}
			}
			if (MakeRandomFloat(0, 100) <= chance)
				MeleeAttack(victim, 100, primary, true);
		}
	}

	//Apply attack speed mods
	if(!multi_attack)
		SetAttackDelay(primary);
	
	if(victim->IsNPC() && victim->EngagedInCombat() == false) {
		CheckEncounterState((Entity*)victim);
		((NPC*)victim)->AddHate(this, 50);
	}

	if (victim->IsEntity() && victim->GetHP() > 0 && ((Entity*)victim)->HasPet()) {
		Entity* pet = 0;
		bool AddHate = false;
		if (victim->IsPlayer()) {
			if (((Player*)victim)->GetInfoStruct()->get_pet_behavior() & 1)
				AddHate = true;
		}
		else
			AddHate = true;
		
		if (AddHate) {
			pet = ((Entity*)victim)->GetPet();
			if (pet)
				pet->AddHate(this, 1, true);
			pet = ((Entity*)victim)->GetCharmedPet();
			if (pet)
				pet->AddHate(this, 1, true);
		}
	}
}

bool Entity::RangeAttack(Spawn* victim, float distance, Item* weapon, Item* ammo, bool multi_attack) {
	if(!victim)
		return false;

	if (IsFeignDown())
		BreakFeign();

	CheckProcs(PROC_TYPE_PHYSICAL_ATTEMPT, victim);
	
	bool item_deleted = false;
	if(weapon && weapon->IsRanged() && ammo && ammo->IsAmmo() && ammo->IsThrown()) {
		if(weapon->ranged_info->range_low <= distance && (weapon->ranged_info->range_high + ammo->thrown_info->range) >= distance) {
			int8 hit_result = DetermineHit(victim, DAMAGE_PACKET_TYPE_RANGE_DAMAGE, ammo->thrown_info->damage_type, ammo->thrown_info->hit_bonus, false);
			if(hit_result == DAMAGE_PACKET_RESULT_SUCCESSFUL) {
				// the bow's damage with the player's Ranged (or Focus) mastery, as for melee weapons; NPCs keep the base damage
				int32 low_damage = weapon->ranged_info->weapon_info.damage_low3;
				int32 high_damage = weapon->ranged_info->weapon_info.damage_high3;
				GetWeaponDamage(weapon, &low_damage, &high_damage);
				DamageSpawn((Entity*)victim, DAMAGE_PACKET_TYPE_RANGE_DAMAGE, ammo->thrown_info->damage_type, low_damage, high_damage + ammo->thrown_info->damage_modifier, 0);
				if (!multi_attack) {
					CheckProcs(PROC_TYPE_OFFENSIVE, victim);
					CheckProcs(PROC_TYPE_PHYSICAL_OFFENSIVE, victim);
				}
			}
			else
				GetZone()->SendDamagePacket(this, victim, DAMAGE_PACKET_TYPE_RANGE_DAMAGE, hit_result, ammo->thrown_info->damage_type, 0, 0);
			
			bool inv_slot_incl = false;
			if(ammo->details.inv_slot_id >= 6)
				inv_slot_incl = true;
			// If is a player subtract ammo
			if (IsPlayer()) {
				if (ammo->details.count > 1) {
					ammo->details.count -= 1;
					ammo->save_needed = true;
				}
				else {
					if(ammo->details.inv_slot_id >= 6) {
						((Player*)this)->equipment_list.RemoveItem(ammo->details.slot_id);
						((Player*)this)->item_list.DestroyItem(ammo->details.index);
						ammo = nullptr; // item is gone
						item_deleted = true;
					}
					else {
						((Player*)this)->equipment_list.RemoveItem(ammo->details.slot_id, true);
						ammo = nullptr;
						item_deleted = true;
					}
				}
				
				Client* client = ((Player*)this)->GetClient();
				if(client) {
					EQ2Packet* outapp = ((Player*)this)->GetEquipmentList()->serialize(client->GetVersion(), (Player*)this);
					if(outapp)
						client->QueuePacket(outapp);
					
					if(inv_slot_incl) {
						EQ2Packet* outapp = client->GetPlayer()->SendInventoryUpdate(client->GetVersion());
						if (outapp)
							client->QueuePacket(outapp);
					}
				}
			}

			if(victim->IsNPC() && victim->EngagedInCombat() == false) {
				CheckEncounterState((Entity*)victim);
				((NPC*)victim)->AddHate(this, 50);
			}

			if (victim->IsEntity() && victim->GetHP() > 0 && ((Entity*)victim)->HasPet()) {
				Entity* pet = 0;
				bool AddHate = false;
				if (victim->IsPlayer()) {
					if (((Player*)victim)->GetInfoStruct()->get_pet_behavior() & 1)
						AddHate = true;
				}
				else
					AddHate = true;

				if (AddHate) {
					pet = ((Entity*)victim)->GetPet();
					if (pet)
						pet->AddHate(this, 1, true);
					pet = ((Entity*)victim)->GetCharmedPet();
					if (pet)
						pet->AddHate(this, 1, true);
				}
			}
			// Check Ranged attack proc
			CheckProcs(PROC_TYPE_RANGED_ATTACK, victim);

			// Check Ranged defence proc
			if (victim->IsEntity())
				((Entity*)victim)->CheckProcs(PROC_TYPE_RANGED_DEFENSE, this);

			SetRangeLastAttackTime(Timer::GetCurrentTime2());
		}
	}
	//Multi Attack roll
	if(!multi_attack && !item_deleted){
		float multi_attack = info_struct.get_multi_attack();
		if(multi_attack > 0){
			float chance = multi_attack;
			if (multi_attack > 100){
				int8 automatic_multi = (int8)floor((float)(multi_attack / 100));
				chance = (multi_attack - (floor((float)(multi_attack / 100) * 100)));
				while(!item_deleted && automatic_multi > 0){
					item_deleted = RangeAttack(victim, 100, weapon, ammo, true);
					automatic_multi--;
				}
			}
			if (!item_deleted && MakeRandomFloat(0, 100) <= chance)
				item_deleted = RangeAttack(victim, 100, weapon, ammo, true);
		}
	}

	//Apply attack speed mods
	if(!multi_attack)
		SetAttackDelay(false, true);
	
	return item_deleted;
}

bool Entity::SpellAttack(Spawn* victim, float distance, LuaSpell* luaspell, int8 damage_type, int32 low_damage, int32 high_damage, int8 crit_mod, bool no_calcs, int8 override_packet_type, bool take_power){
	if(!victim || !luaspell || !luaspell->spell)
		return false;

	Spell* spell = luaspell->spell;
	Skill* skill = nullptr;
	int8 packet_type = DAMAGE_PACKET_TYPE_SPELL_DAMAGE;
	
	if(override_packet_type) {
		packet_type = override_packet_type;
	}
	
	int8 hit_result = 0;
	bool is_tick = false; // if spell is already active, this is a tick
	// A spell with a duration is made active before its cast() runs, so being active is not enough:
	// num_calls stays 0 until cast() has returned, and the first hit has to roll and may crit
	if (GetZone()->GetSpellProcess()->GetActiveSpells()->count(luaspell) && luaspell->num_calls > 0){
		hit_result = DAMAGE_PACKET_RESULT_SUCCESSFUL;
		is_tick = true;
	}
	else if(spell->GetSpellData()->type == SPELL_BOOK_TYPE_COMBAT_ART)
		hit_result = DetermineHit(victim, packet_type, damage_type, 0, false, luaspell);
	else
		hit_result = DetermineHit(victim, packet_type, damage_type, 0, true, luaspell);
	
	if(victim->IsEntity()) {
		CheckEncounterState((Entity*)victim);
	}
	
	CheckProcs(PROC_TYPE_MAGICAL_ATTEMPT, victim);

	// effects rolled before cast(): the damage roll only decides the damage, so a miss does not cancel the effects
	if(luaspell->effect_rolled && !is_tick)
		luaspell->damage_rolls[victim->GetID()] = (hit_result == DAMAGE_PACKET_RESULT_SUCCESSFUL);

	// a combat art not rolled before cast(): its first hit roll on each target decides the whole art there
	bool art_first_roll = !luaspell->effect_rolled && !is_tick && spell->GetSpellData()->type == SPELL_BOOK_TYPE_COMBAT_ART &&
		luaspell->damage_rolls.count(victim->GetID()) == 0;
	if(art_first_roll)
		luaspell->damage_rolls[victim->GetID()] = (hit_result == DAMAGE_PACKET_RESULT_SUCCESSFUL);
	
	bool successful_hit = true;
	if(hit_result == DAMAGE_PACKET_RESULT_SUCCESSFUL) {
		luaspell->last_spellattack_hit = true;
		//If this spell is a tick and has already crit, force the tick to crit
		if(is_tick){
			if(luaspell->crit)
				crit_mod = 1;
			else
				crit_mod = 2;
		}
		DamageSpawn((Entity*)victim, packet_type, damage_type, low_damage, high_damage, spell->GetName(), crit_mod, is_tick, no_calcs, false, take_power, luaspell);
		
		CheckProcs(PROC_TYPE_OFFENSIVE, victim);
		CheckProcs(PROC_TYPE_MAGICAL_OFFENSIVE, victim);
	}
	else {
		successful_hit = false;
		if(hit_result == DAMAGE_PACKET_RESULT_RESIST && !luaspell->effect_rolled)
			luaspell->resisted = true;
		// a combat art whose first hit on a target misses, or is dodged, parried or blocked, carries none of its
		// other effects on that target: no stun, debuff, hate, sub-cast, interrupt or later damage (per target)
		if(art_first_roll) {
			luaspell->AddEffectResisted(victim->GetID());
			if(luaspell->AllTargetsResisted())
				luaspell->resisted = true;
		}
		if(victim->IsNPC())
			((NPC*)victim)->AddHate(this, 5);
		luaspell->last_spellattack_hit = false;
		GetZone()->SendDamagePacket(this, victim, DAMAGE_PACKET_TYPE_SPELL_DAMAGE, hit_result, damage_type, 0, spell->GetName());
	}
	if(EngagedInCombat() == false)
	{
		LogWrite(MISC__TODO, 1, "TODO", "//It would probably be better to add a column to the spells table for 'starts autoattack'\nfile: %s, func: %s, Line: %i", __FILE__, __FUNCTION__, __LINE__);
		int8 class1_ = GetInfoStruct()->get_class1();
		if(class1_ == COMMONER ||
			class1_ == FIGHTER ||
			class1_ == WARRIOR ||
			class1_ == GUARDIAN ||
			class1_ == BERSERKER ||
			class1_ == BRAWLER ||
			class1_ == MONK ||
			class1_ == BRUISER ||
			class1_ == CRUSADER ||
			class1_ == SHADOWKNIGHT ||
			class1_ == PALADIN ||
			class1_ == SCOUT ||
			class1_ == ROGUE ||
			class1_ == SWASHBUCKLER ||
			class1_ == BRIGAND ||
			class1_ == BARD ||
			class1_ == TROUBADOR ||
			class1_ == DIRGE ||
			class1_ == PREDATOR ||
			class1_ == RANGER ||
			class1_ == ASSASSIN ||
			class1_ == ANIMALIST ||
			class1_ == BEASTLORD ||
			class1_ == SHAPER || 
			class1_ == CHANNELER) //note: it would probably be better to add a column to the spells table for "starts autoattack".
		{
			if (victim->IsNPC())
				((NPC*)victim)->AddHate(this, 5);
			else {
				Client* client = 0;
				if(IsPlayer())
					client = ((Player*)this)->GetClient();
				if(client) {
					client->GetPlayer()->InCombat(true, client->GetPlayer()->GetRangeAttack());
				}
				InCombat(true);
			}
		}
	}

	if (victim->IsEntity() && victim->GetHP() > 0 && ((Entity*)victim)->HasPet()) {
		Entity* pet = 0;
		bool AddHate = false;
		if (victim->IsPlayer()) {
			if (((Player*)victim)->GetInfoStruct()->get_pet_behavior() & 1)
				AddHate = true;
		}
		else
			AddHate = true;

		if (AddHate) {
			pet = ((Entity*)victim)->GetPet();
			if (pet)
				pet->AddHate(this, 1, true);
			pet = ((Entity*)victim)->GetCharmedPet();
			if (pet)
				pet->AddHate(this, 1, true);
		}
	}

	return successful_hit;
}

bool Entity::ProcAttack(Spawn* victim, int8 damage_type, int32 low_damage, int32 high_damage, string name, string success_msg, string effect_msg) {
	if (!victim || !victim->IsEntity() || !NPCMayHarm((Entity*)victim))
		return false;

	int8 hit_result = DetermineHit(victim, DAMAGE_PACKET_TYPE_SPELL_DAMAGE, damage_type, 0, true);

	if (hit_result == DAMAGE_PACKET_RESULT_SUCCESSFUL) {
		DamageSpawn((Entity*)victim, DAMAGE_PACKET_TYPE_SPELL_DAMAGE, damage_type, low_damage, high_damage, name.c_str());

		if (success_msg.length() > 0) {
			Client* client = 0;
			if(IsPlayer())
				client = ((Player*)this)->GetClient();
			if(client) {
				std::string castMsg = std::string(success_msg);
				SpellProcess::ReplaceEffectTokens(castMsg, (Spawn*)this, victim);
				client->Message(CHANNEL_YOU_CAST, castMsg.c_str());
			}
		}
		if (effect_msg.length() > 0) {
			std::string effectMsg = std::string(effect_msg);
			SpellProcess::ReplaceEffectTokens(effectMsg, (Spawn*)this, victim);
			GetZone()->SimpleMessage(CHANNEL_SPELLS, effectMsg.c_str(), victim, 50);
		}
	}
	else {
		if(victim->IsNPC())
			((NPC*)victim)->AddHate(this, 5);
		GetZone()->SendDamagePacket(this, victim, DAMAGE_PACKET_TYPE_SPELL_DAMAGE, hit_result, damage_type, 0, name.c_str());
	}
	

	if (victim->IsEntity() && victim->GetHP() > 0 && ((Entity*)victim)->HasPet()) {
		Entity* pet = 0;
		bool AddHate = false;
		if (victim->IsPlayer()) {
			if (((Player*)victim)->GetInfoStruct()->get_pet_behavior() & 1)
				AddHate = true;
		}
		else
			AddHate = true;

		if (AddHate) {
			pet = ((Entity*)victim)->GetPet();
			if (pet)
				pet->AddHate(this, 1, true);
			pet = ((Entity*)victim)->GetCharmedPet();
			if (pet)
				pet->AddHate(this, 1, true);
		}
	}

	return true;
}

// this is used exclusively by LUA, heal_type is forced lower case via boost::lower(heal_type); in the LUA Functions used by this
bool Entity::SpellHeal(Spawn* target, float distance, LuaSpell* luaspell, string heal_type, int32 low_heal, int32 high_heal, int8 crit_mod, bool no_calcs, string custom_spell_name){
	 if(!target || !luaspell || !luaspell->spell || (target->IsPrivateSpawn() && !target->AllowedAccess(this)))
		return false;

	 if (!target->Alive())
		 return false;

	 // a power transfer is wasted only on a target at full power, a heal only on a target at full health
	 if (heal_type == "power") {
		 if (target->GetPower() >= target->GetTotalPower())
			 return true;
	 }
	 else if (target->GetHP() == target->GetTotalHP())
		 return true;

	 int32 heal_amt = 0;
	 bool crit = false;

	 if(high_heal < low_heal)
		 high_heal = low_heal;
	 if(high_heal == low_heal)
		 heal_amt = high_heal;
	 else
		 heal_amt = MakeRandomInt(low_heal, high_heal);

	 if(!no_calcs){
		// if spell is already active, this is a tick
		bool is_tick = GetZone()->GetSpellProcess()->GetActiveSpells()->count(luaspell);

		//if is a tick and the spell has crit, force crit, else disable
		if(is_tick){
			if(luaspell->crit)
				crit_mod = 1;
			else
				crit_mod = 2;
		}
		
		if (heal_amt > 0){
			if(target->IsEntity())
				heal_amt = (int32)CalculateHealAmount((Entity*)target, (sint32)heal_amt, crit_mod, &crit);
			else
				heal_amt = (int32)CalculateHealAmount(nullptr, (sint32)heal_amt, crit_mod, &crit);
		}
	}

	int16 type = 0;
	if (heal_type == "heal") {
		if(crit)
			type = HEAL_PACKET_TYPE_CRIT_HEAL;
		else
			type = HEAL_PACKET_TYPE_SIMPLE_HEAL;
		//apply heal
		
		if (target->GetHP() + (sint32)heal_amt > target->GetTotalHP())
			heal_amt = target->GetTotalHP() - target->GetHP();
		target->SetHP(target->GetHP() + heal_amt);

		/*
		if (target->GetHP() + (sint32)heal_amt > target->GetTotalHP())
			target->SetHP(target->GetTotalHP());
		else
			target->SetHP(target->GetHP() + heal_amt);
		*/
	}
	else if (heal_type == "power"){
		if(crit)
			type = HEAL_PACKET_TYPE_CRIT_MANA;
		else
			type = HEAL_PACKET_TYPE_SIMPLE_MANA;
		//give power
		if (target->GetPower() + (sint32)heal_amt > target->GetTotalPower())
			heal_amt = target->GetTotalPower() - target->GetPower();
		target->SetPower(target->GetPower() + heal_amt);

		/*
		if (target->GetPower() + (sint32)heal_amt > target->GetTotalPower())
			target->SetPower(target->GetTotalPower());
		else
			target->SetPower(target->GetPower() + heal_amt);
		*/
	}
	/*else if (heal_type == "Savagery"){
		if(crit)
			type = HEAL_PACKET_TYPE_CRIT_SAVAGERY;
		else
			type = HEAL_PACKET_TYPE_SAVAGERY;
	}
	else if (heal_type == "Repair"){
		if(crit)
			type = HEAL_PACKET_TYPE_CRIT_REPAIR;
		else
			type = HEAL_PACKET_TYPE_REPAIR;
	}*/
	else{ //default to heal if type cannot be determined
		if(crit)
			type = HEAL_PACKET_TYPE_CRIT_HEAL;
		else
			type = HEAL_PACKET_TYPE_SIMPLE_HEAL;

		if (target->GetHP() + (sint32)heal_amt > target->GetTotalHP())
			heal_amt = target->GetTotalHP() - target->GetHP();
		target->SetHP(target->GetHP() + heal_amt);
		/*
		if (target->GetHP() + (sint32)heal_amt > target->GetTotalHP())
			target->SetHP(target->GetTotalHP());
		else
			target->SetHP(target->GetHP() + heal_amt);
		*/
	}

	target->GetZone()->TriggerCharSheetTimer();
	if (heal_amt > 0)
		GetZone()->SendHealPacket(this, target, type, heal_amt, custom_spell_name.length() > 0 ? (char*)custom_spell_name.c_str() : luaspell->spell->GetName());
	CheckProcs(PROC_TYPE_HEALING, target);
	CheckProcs(PROC_TYPE_BENEFICIAL, target);

	// Heal hate: half the amount healed, split evenly between the NPCs that hate the healed target
	// (self-heals included), at least 1 each. Healing a target in a fight with 3 mobs gives each mob
	// a third of the hate, not the full amount three times.
	if (target->IsEntity() && heal_amt > 0 && GetZone()) {
		((Entity*)target)->MHatedBy.lock();
		set<int32> hatedByCopy(((Entity*)target)->HatedBy);
		((Entity*)target)->MHatedBy.unlock();

		vector<Entity*> haters;
		for (set<int32>::iterator itr = hatedByCopy.begin(); itr != hatedByCopy.end(); itr++) {
			Spawn* spawn = GetZone()->GetSpawnByID(*itr);
			if (spawn && spawn != this && spawn->IsEntity() && spawn->Alive())
				haters.push_back((Entity*)spawn);
		}

		if (!haters.empty()) {
			sint32 hate_amt = (sint32)(heal_amt / 2) / (sint32)haters.size();
			if (hate_amt < 1)
				hate_amt = 1;

			for (vector<Entity*>::iterator hitr = haters.begin(); hitr != haters.end(); hitr++) {
				CheckEncounterState(*hitr);
				(*hitr)->AddHate(this, hate_amt);
			}
		}
	}

	return true;
}

int8 Entity::DetermineHit(Spawn* victim, int8 type, int8 damage_type, float ToHitBonus, bool is_caster_spell, LuaSpell* lua_spell){
	if(lua_spell) {
		lua_spell->is_damage_spell = true;
	}
	if(!victim) {
		return DAMAGE_PACKET_RESULT_MISS;
	}

	if(victim->GetInvulnerable()) {
		return DAMAGE_PACKET_RESULT_INVULNERABLE;
	}

	bool behind = false;
	
	// move this above the if statement to assure skill-ups on successful damage return
	Skill* skill = GetSkillByWeaponType(type, damage_type, true);
	
	// Monk added with Brawler to 360 degree support per KoS Prima Official eGuide Fighter: Monk, pg 138, denoted '360-Degree Avoidance!'
	if(!victim->IsEntity() || (!is_caster_spell && victim->GetAdventureClass() != BRAWLER && victim->GetAdventureClass() != MONK && (behind = BehindTarget(victim)))) {
		return DAMAGE_PACKET_RESULT_SUCCESSFUL;
	}

	// hostile spells (players and NPCs alike) land by con colour; tradeskill spells keep the roll below
	bool is_tradeskill = lua_spell && lua_spell->spell && lua_spell->spell->GetSpellData()->spell_book_type == SPELL_BOOK_TYPE_TRADESKILL;
	if(is_caster_spell && !is_tradeskill) {
		float land_chance = GetSpellLandChance((Entity*)victim, damage_type, lua_spell, ToHitBonus);
		float roll = MakeRandomFloat(0.0f, 100.0f);
		return roll < land_chance ? DAMAGE_PACKET_RESULT_SUCCESSFUL : DAMAGE_PACKET_RESULT_RESIST;
	}

	float bonus = ToHitBonus;

	float skillAddedByWeapon = 0.0f;
	if(skill)
	{
		int16 skillID = master_item_list.GetItemStatIDByName(skill->name.data);
		if(skillID != 0xFFFFFFFF)
		{
			MStats.lock();
			skillAddedByWeapon = stats[skillID];
			if(!is_caster_spell) {
				float item_stat_weapon_skill = stats[ITEM_STAT_WEAPON_SKILLS];
				skillAddedByWeapon += item_stat_weapon_skill;
			}
			MStats.unlock();
			
			float max_bonus_skill = GetRuleSkillMaxBonus();
			if(skillAddedByWeapon > max_bonus_skill) {
				skillAddedByWeapon = max_bonus_skill;
			}
		}
	}
	
	// skill buffs and debuffs (and gear) of an attacker without the weapon skill, capped like skillAddedByWeapon
	float npc_skill_bonus = 0.0f;
	if (skill)
		bonus += (skill->current_val+skillAddedByWeapon) / 25;
	else if (!is_caster_spell && IsNPC()) {
		// NPCs have no weapon skills: their weapon skill buffs and debuffs still move the hit chance
		int32 npc_skill_stat = 0xFFFFFFFF;
		if (type == DAMAGE_PACKET_TYPE_RANGE_DAMAGE)
			npc_skill_stat = ITEM_STAT_RANGED;
		else if (damage_type == DAMAGE_PACKET_DAMAGE_TYPE_SLASH)
			npc_skill_stat = ITEM_STAT_SLASHING;
		else if (damage_type == DAMAGE_PACKET_DAMAGE_TYPE_CRUSH)
			npc_skill_stat = ITEM_STAT_CRUSHING;
		else if (damage_type == DAMAGE_PACKET_DAMAGE_TYPE_PIERCE)
			npc_skill_stat = ITEM_STAT_PIERCING;

		if (npc_skill_stat != 0xFFFFFFFF) {
			npc_skill_bonus = std::min(GetStat(npc_skill_stat) + GetStat(ITEM_STAT_WEAPON_SKILLS), GetRuleSkillMaxBonus());
			bonus += npc_skill_bonus / 25;
		}
	}
		
	if(is_caster_spell && lua_spell) {
		if(lua_spell->spell->GetSpellData()->resistibility > 0) {
			float pivot = 0.6f; // Central resistibility point (we seem to have .65 - .75 for our resistability usually)
			float scale_factor = 1.25f; // steepness control

			// Clamps to avoid extreme values
			float resistibility = std::clamp(lua_spell->spell->GetSpellData()->resistibility, 0.0f, 1.0f);
			// Calculate marginalized resistibility
			float marginalized_resistibility = 1.0f - exp(-scale_factor * (resistibility - pivot));

			// Adjust bonus based on marginalized resistibility
			bonus -= marginalized_resistibility * 100.0f;
		}
	
		LogWrite(COMBAT__DEBUG, 9, "Combat", "SpellResist: resistibility %f, bonus %f", lua_spell->spell->GetSpellData()->resistibility, bonus);
		// Here we take into account Subjugation, Disruption and Ordination (debuffs)
		if(lua_spell->spell->GetSpellData()->mastery_skill) {
			int32 master_skill_reduce = rule_manager.GetZoneRule(GetZoneID(), R_Spells, MasterSkillReduceSpellResist)->GetInt32();
			if(master_skill_reduce < 1)
				master_skill_reduce = 25;
			if(IsPlayer() && lua_spell->spell->GetSpellData()->spell_book_type == SPELL_BOOK_TYPE_TRADESKILL && 
			   !((Player*)this)->GetSkills()->HasSkill(lua_spell->spell->GetSpellData()->mastery_skill)) {
				((Player*)this)->AddSkill(lua_spell->spell->GetSpellData()->mastery_skill, 1, ((Player*)this)->GetLevel() * 5, true);
			}
			
			Skill* master_skill = GetSkillByID(lua_spell->spell->GetSpellData()->mastery_skill, true);
			if(master_skill && (lua_spell->spell->GetSpellData()->spell_book_type == SPELL_BOOK_TYPE_TRADESKILL || 
			  ((master_skill->name.data == "Subjugation" || master_skill->name.data == "Disruption" || master_skill->name.data == "Ordination" || master_skill->name.data == "Aggression")))) {
				float item_stat_bonus = 0.0f;
				int32 item_stat = master_item_list.GetItemStatIDByName(::ToLower(master_skill->name.data));
				if(item_stat != 0xFFFFFFFF) {
					item_stat_bonus = GetStat(item_stat);
				}
				bonus += (master_skill->current_val + item_stat_bonus) / master_skill_reduce;
				LogWrite(COMBAT__DEBUG, 9, "Combat", "SpellResistMasterySkill: skill %u, stat bonus %f, mastery skill reduce %u, bonus %f", master_skill->current_val, item_stat_bonus, master_skill_reduce, bonus);

			}
		}
		
	}
	
	if (victim->IsEntity())
		bonus -= ((Entity*)victim)->GetDamageTypeResistPercentage(damage_type);
	
	LogWrite(COMBAT__DEBUG, 9, "Combat", "DamageResistPercent: type %u, bonus %f", damage_type, bonus);


	Entity* entity_victim = (Entity*)victim;
	float chance = 80 + bonus; //80% base chance that the victim will get hit (plus bonus)

	// harder to hit, land a spell on or avoid a higher level target, easier against a lower one (both ways, players and NPCs)
	if(!lua_spell || lua_spell->spell->GetSpellData()->spell_book_type != SPELL_BOOK_TYPE_TRADESKILL) {
		float per_level = rule_manager.GetZoneRule(GetZoneID(), R_Combat, LevelDifferenceHitModifier)->GetFloat();
		sint16 attacker_level = GetInfoStruct()->get_effective_level() != 0 ? GetInfoStruct()->get_effective_level() : GetLevel();
		sint16 victim_level = entity_victim->GetInfoStruct()->get_effective_level() != 0 ? entity_victim->GetInfoStruct()->get_effective_level() : entity_victim->GetLevel();
		chance -= per_level * (victim_level - attacker_level);
		LogWrite(COMBAT__DEBUG, 9, "Combat", "LevelDifference: attacker %i, victim %i, chance %f", attacker_level, victim_level, chance);
	}
	sint16 roll_chance = 100;
	if(is_caster_spell) {
		chance += CalculateLevelStatBonus(GetWis());
	}
	if(skill)
		roll_chance -= skill->current_val / 10;
	// the attacker's weapon skill with its capped bonus; without the skill (NPCs) it counts at the 5 x level cap
	sint32 weapon_skill_val = skill ? (sint32)skill->current_val : -1;

	LogWrite(COMBAT__DEBUG, 9, "Combat", "Chance: fchance %f, roll_chance %i", chance, roll_chance);

	if(!is_caster_spell){ // melee or range attack		
		skill = GetSkillByName("Offense", true); //add this skill for NPCs
		if(skill)
			roll_chance -= skill->current_val / 25;

		if(entity_victim->IsImmune(IMMUNITY_TYPE_RIPOSTE))
		return DAMAGE_PACKET_RESULT_RIPOSTE;

		// NPC victims (not bots): the landing chance is the con table, and the swings that don't land are split
		// into parries (a share of them ripostes), dodges (blocks with a shield) and misses
		if(victim->IsNPC() && !victim->IsBot())
			return DetermineHitOnNPC(entity_victim, type, ToHitBonus, behind, weapon_skill_val, skillAddedByWeapon, npc_skill_bonus);

		// Avoidance Instructions: https://forums.daybreakgames.com/eq2/index.php?threads/avoidance-faq.482979/

		/*Parry: reads as parry in the avoidance tooltip, increased by items with +parry on them
		  Caps at 70%. For plate tanks, works in the front quadrant only, for brawlers this is 360 degrees.
		  A small % of parries will be ripostes, which not only avoid the attack but also damage your attacker
		*/

		skill = entity_victim->GetSkillByName("Parry", true);
		if(skill){
			float parryChance = entity_victim->GetInfoStruct()->get_parry();
			float chanceValue = (100.0f - parryChance);

			if(chanceValue < 10.0f) { // min default per https://eq2.fandom.com/wiki/Update:29
				chanceValue = 10.0f; // this becomes 5.0f at EoF
			}
			
			if(rand()%roll_chance >= chanceValue){ //successful parry
				/* You may only riposte things in the front quadrant.
				Riposte is based off of parry: a certain % of parries turn into ripostes.
				*/
				if(!behind && victim->InFrontSpawn((Spawn*)this, victim->GetX(), victim->GetZ())) { // if the attacker is not behind the victim, and the victim is facing the attacker (in front of spawn) then we can riposte
					float riposteChanceValue = parryChance / 7.0f; //  Riposte is based off of parry: a certain % of parries turn into ripostes. Unknown what the value is divided by, 7 to make it 10% even.
						if(rand()%100 <= riposteChanceValue) {
							entity_victim->CheckProcs(PROC_TYPE_RIPOSTE, this);
							return DAMAGE_PACKET_RESULT_RIPOSTE;
						}
				}
				entity_victim->CheckProcs(PROC_TYPE_PARRY, this);
				return DAMAGE_PACKET_RESULT_PARRY;
			}
		}

		skill = nullptr;

		bool deflects = entity_victim->DeflectsInsteadOfBlocking();
		if(deflects)
			skill = entity_victim->GetSkillByName("Deflection", true);

		// get_block() and get_avoidance_base() are shares of all attacks (what the character sheet shows):
		// turn them into the chance on the attacks that got past parry, then past block
		float parryShare = entity_victim->GetInfoStruct()->get_parry();
		float blockShare = entity_victim->GetInfoStruct()->get_block();
		float blockChance = parryShare < 99.0f ? blockShare * 100.0f / (100.0f - parryShare) : 0.0f;

		if(blockChance > 0.0f)
		{
			float chanceValue = (100.0f - blockChance);
			\
			if(chanceValue < 30.0f) { // min default per https://eq2.fandom.com/wiki/Update:29
				chanceValue = 30.0f; // this becomes 25.0f at EoF
			}
			/* Non-brawlers may only block things in the front quadrant.
			Riposte is based off of parry: a certain % of parries turn into ripostes.
			*/
			float rnd = rand()%roll_chance;	
			if(rnd >= chanceValue){ //successful block
				if(deflects || (!behind && victim->InFrontSpawn((Spawn*)this, victim->GetX(), victim->GetZ()))) { // if the attacker is not behind the victim, and the victim is facing the attacker (in front of spawn) then we can block
					entity_victim->CheckProcs(PROC_TYPE_BLOCK, this);
					return deflects ? DAMAGE_PACKET_RESULT_DEFLECT : DAMAGE_PACKET_RESULT_BLOCK;
				}
			}
		}

		skill = entity_victim->GetSkillByName("Defense", true);

		// calculated in Entity::CalculateBonuses
		float dodgeShare = entity_victim->GetInfoStruct()->get_avoidance_base();
		float dodgeChance = (parryShare + blockShare) < 99.0f ? dodgeShare * 100.0f / (100.0f - parryShare - blockShare) : 0.0f;
		if(dodgeChance > 0.0f)
		{
			float chanceValue = (100.0f - dodgeChance);
			// a float roll, so the fractions of a percent from AGI count
			float rnd = MakeRandomFloat(0.0f, (float)roll_chance);
			if(rnd >= chanceValue){ //successful dodge
				entity_victim->CheckProcs(PROC_TYPE_EVADE, this);
				return DAMAGE_PACKET_RESULT_DODGE;//successfully dodged
			}
		}
		if(rand() % roll_chance >= chance)
			return DAMAGE_PACKET_RESULT_MISS; //successfully avoided
	}
	else{
		float focus_skill_with_bonus = entity_victim->CalculateSkillWithBonus("Spell Avoidance", ITEM_STAT_SPELL_AVOIDANCE, true);
		int16 effective_level = entity_victim->GetInfoStruct()->get_effective_level() != 0 ? entity_victim->GetInfoStruct()->get_effective_level() : entity_victim->GetLevel();
		focus_skill_with_bonus += entity_victim->CalculateLevelStatBonus(entity_victim->GetWis());
		chance -= ((focus_skill_with_bonus)/10);
		LogWrite(COMBAT__DEBUG, 9, "Combat", "SpellAvoidChance: fchance %f, focus with skill bonus %f", chance, focus_skill_with_bonus);
		if(rand()%roll_chance >= chance) {
			return DAMAGE_PACKET_RESULT_RESIST; //successfully resisted	
		}
	}

	return DAMAGE_PACKET_RESULT_SUCCESSFUL;
}

// Melee, ranged and combat arts against an NPC victim (not a bot). The landing chance T comes from the con table
// MeleeHitChanceByCon, moved by the attacker's weapon skill against 5 x level (at most 5 points either way) and the
// ammo hit bonus. The 100 - T swings that don't land are split by NPCAvoidanceSplit into parries, dodges (blocks
// when the NPC holds a shield) and plain misses; NPCRiposteShareOfParry percent of the parries in front are ripostes.
// weapon_skill is the attacker's skill value (-1 without the skill, counted at the cap), weapon_skill_bonus its
// capped gear and buff bonus, npc_skill_bonus the capped bonus of an attacker without the skill.
int8 Entity::DetermineHitOnNPC(Entity* victim, int8 type, float ToHitBonus, bool behind, sint32 weapon_skill, float weapon_skill_bonus, float npc_skill_bonus) {
	static const float default_by_con[7] = { 97.0f, 95.0f, 90.0f, 85.0f, 78.0f, 70.0f, 60.0f };
	static const float default_split[3] = { 40.0f, 30.0f, 30.0f };

	sint16 attacker_level = GetInfoStruct()->get_effective_level() != 0 ? GetInfoStruct()->get_effective_level() : GetLevel();
	sint16 victim_level = victim->GetInfoStruct()->get_effective_level() != 0 ? victim->GetInfoStruct()->get_effective_level() : victim->GetLevel();
	if(attacker_level < 1)
		attacker_level = 1;
	if(victim_level < 1)
		victim_level = 1;

	int8 con = GetArrowColorForLevels(attacker_level, victim_level);
	if(con > ARROW_COLOR_RED)
		con = ARROW_COLOR_RED;

	float by_con[7];
	int8 parsed = ParseRuleFloatList(rule_manager.GetZoneRule(GetZoneID(), R_Combat, MeleeHitChanceByCon)->GetString(), by_con, 7);
	float base = parsed == 7 ? by_con[con] : default_by_con[con];

	float skill_cap = 5.0f * attacker_level;
	float skill_value = weapon_skill >= 0 ? (float)weapon_skill + weapon_skill_bonus : skill_cap + npc_skill_bonus;
	float skill_adj = std::clamp((skill_value - skill_cap) / 10.0f, -5.0f, 5.0f);

	float land = std::clamp(base + skill_adj + ToHitBonus, 5.0f, 98.0f);
	float avoid = 100.0f - land;

	float split[3];
	if(ParseRuleFloatList(rule_manager.GetZoneRule(GetZoneID(), R_Combat, NPCAvoidanceSplit)->GetString(), split, 3) != 3 ||
	   split[0] < 0.0f || split[1] < 0.0f || split[2] < 0.0f || split[0] + split[1] + split[2] <= 0.0f) {
		split[0] = default_split[0];
		split[1] = default_split[1];
		split[2] = default_split[2];
	}
	float split_total = split[0] + split[1] + split[2];
	float parry_below = avoid * split[0] / split_total;
	float dodge_below = avoid * (split[0] + split[1]) / split_total;

	float roll = MakeRandomFloat(0.0f, 100.0f);
	LogWrite(COMBAT__DEBUG, 9, "Combat", "NPCAvoid: %s -> %s, con %u base %.1f, skill %.1f (%.0f vs %.0f), to hit %.1f, T %.1f, B %.1f, r %.2f",
		GetName(), victim->GetName(), con, base, skill_adj, skill_value, skill_cap, ToHitBonus, land, avoid, roll);

	if(roll < parry_below) {
		// ripostes only against melee swings from the front
		if(type != DAMAGE_PACKET_TYPE_RANGE_DAMAGE && !behind && victim->InFrontSpawn((Spawn*)this, victim->GetX(), victim->GetZ())) {
			float riposte_share = rule_manager.GetZoneRule(GetZoneID(), R_Combat, NPCRiposteShareOfParry)->GetFloat();
			if(MakeRandomFloat(0.0f, 100.0f) < riposte_share) {
				LogWrite(COMBAT__DEBUG, 9, "Combat", "NPCAvoid: riposte");
				victim->CheckProcs(PROC_TYPE_RIPOSTE, this);
				return DAMAGE_PACKET_RESULT_RIPOSTE;
			}
		}
		LogWrite(COMBAT__DEBUG, 9, "Combat", "NPCAvoid: parry");
		victim->CheckProcs(PROC_TYPE_PARRY, this);
		return DAMAGE_PACKET_RESULT_PARRY;
	}

	if(roll < dodge_below) {
		bool has_shield = false;
		EquipmentItemList* equipment = victim->GetEquipmentList();
		if(equipment) {
			equipment->MEquipmentItems.lock();
			Item* secondary = equipment->items[EQ2_SECONDARY_SLOT];
			has_shield = secondary && secondary->details.item_id > 0 && secondary->IsShield();
			equipment->MEquipmentItems.unlock();
		}
		if(has_shield) {
			LogWrite(COMBAT__DEBUG, 9, "Combat", "NPCAvoid: block");
			victim->CheckProcs(PROC_TYPE_BLOCK, this);
			return DAMAGE_PACKET_RESULT_BLOCK;
		}
		LogWrite(COMBAT__DEBUG, 9, "Combat", "NPCAvoid: dodge");
		victim->CheckProcs(PROC_TYPE_EVADE, this);
		return DAMAGE_PACKET_RESULT_DODGE;
	}

	if(roll < avoid) {
		LogWrite(COMBAT__DEBUG, 9, "Combat", "NPCAvoid: miss");
		return DAMAGE_PACKET_RESULT_MISS;
	}

	return DAMAGE_PACKET_RESULT_SUCCESSFUL;
}

float Entity::GetSpellLandChance(Entity* victim, int8 damage_type, LuaSpell* lua_spell, float bonus) {
	static const float default_by_con[7] = { 97.0f, 95.0f, 90.0f, 85.0f, 78.0f, 70.0f, 60.0f };

	sint16 caster_level = GetInfoStruct()->get_effective_level() != 0 ? GetInfoStruct()->get_effective_level() : GetLevel();
	sint16 victim_level = victim->GetInfoStruct()->get_effective_level() != 0 ? victim->GetInfoStruct()->get_effective_level() : victim->GetLevel();
	if(caster_level < 1)
		caster_level = 1;
	if(victim_level < 1)
		victim_level = 1;

	int8 con = GetArrowColorForLevels(caster_level, victim_level);
	if(con > ARROW_COLOR_RED)
		con = ARROW_COLOR_RED;

	// the rule lists seven comma separated numbers; anything else falls back to the defaults
	float by_con[7];
	const char* table = rule_manager.GetZoneRule(GetZoneID(), R_Spells, SpellLandChanceByCon)->GetString();
	int8 parsed = ParseRuleFloatList(table, by_con, 7);
	float chance = parsed == 7 ? by_con[con] : default_by_con[con];

	// resistibility against the usual value for the spell's tier: class spells run 0.90 at tier 1 down to 0.76 at tier 10
	float resist_adj = 0.0f;
	if(lua_spell && lua_spell->spell && lua_spell->spell->GetSpellData()->resistibility > 0) {
		int8 tier = lua_spell->spell->GetSpellTier();
		if(tier < 1)
			tier = 1;
		float usual = 0.90f - (tier - 1) * (0.14f / 9.0f);
		resist_adj = std::clamp((usual - lua_spell->spell->GetSpellData()->resistibility) * 20.0f, -3.0f, 3.0f);
	}

	// the spell tier's hit bonus, a fraction (0.20 = +20 points): spells "difficult to resist" such as Harm Touch
	float hit_bonus = 0.0f;
	if(lua_spell && lua_spell->spell)
		hit_bonus = std::clamp(lua_spell->spell->GetSpellData()->hit_bonus, 0.0f, 1.0f) * 100.0f;

	// mastery skill (Subjugation, Disruption, Ordination, Aggression) against Spell Avoidance, each compared with
	// 5 x level, the cap a level appropriate character has; a caster without the skill (NPCs) counts as capped
	float mastery = 5.0f * caster_level;
	if(lua_spell && lua_spell->spell && lua_spell->spell->GetSpellData()->mastery_skill) {
		Skill* master_skill = GetSkillByID(lua_spell->spell->GetSpellData()->mastery_skill, true);
		// a caster without the skill (NPCs) is counted at the cap, plus its skill buffs and debuffs
		Skill* mastery_def = master_skill ? master_skill : master_skill_list.GetSkill(lua_spell->spell->GetSpellData()->mastery_skill);
		if(mastery_def && (mastery_def->name.data == "Subjugation" || mastery_def->name.data == "Disruption" ||
		   mastery_def->name.data == "Ordination" || mastery_def->name.data == "Aggression")) {
			float item_bonus = 0.0f;
			int32 item_stat = master_item_list.GetItemStatIDByName(::ToLower(mastery_def->name.data));
			if(item_stat != 0xFFFFFFFF)
				item_bonus = std::min(GetStat(item_stat), GetRuleSkillMaxBonus());
			mastery = (master_skill ? (float)master_skill->current_val : mastery) + item_bonus;
		}
	}
	// Spell Avoidance never trains (players sit at 1/1, NPCs have none): count it at the cap, plus gear
	float avoidance = 5.0f * victim_level + std::min(victim->GetStat(ITEM_STAT_SPELL_AVOIDANCE), victim->GetRuleSkillMaxBonus());
	float skill_adj = std::clamp(((mastery - 5.0f * caster_level) - (avoidance - 5.0f * victim_level)) / 10.0f, -5.0f, 5.0f);

	// the target's resist for the damage type: -1 per 2 points per level of the target, at most -10
	// (most NPCs have none, a player with no gear loses about 1)
	float type_resist = victim->GetDamageTypeResist(damage_type);
	float resist_stat_adj = -std::clamp(type_resist / (2.0f * victim_level), 0.0f, 10.0f);

	float land = std::clamp(chance + resist_adj + hit_bonus + skill_adj + resist_stat_adj + bonus, 5.0f, 98.0f);
	LogWrite(COMBAT__DEBUG, 9, "Combat", "SpellLand: %s -> %s, con %u base %.1f, resistibility %.1f, hit bonus %.1f, skill %.1f (mastery %.0f, avoidance %.0f), resist %.1f (%.0f), land %.1f",
		GetName(), victim->GetName(), con, chance, resist_adj, hit_bonus, skill_adj, mastery, avoidance, resist_stat_adj, type_resist, land);
	return land;
}

float Entity::GetDamageTypeResist(int8 damage_type) {
	switch(damage_type) {
	case DAMAGE_PACKET_DAMAGE_TYPE_HEAT:
		return GetInfoStruct()->get_heat();
	case DAMAGE_PACKET_DAMAGE_TYPE_COLD:
		return GetInfoStruct()->get_cold();
	case DAMAGE_PACKET_DAMAGE_TYPE_MAGIC:
		return GetInfoStruct()->get_magic();
	case DAMAGE_PACKET_DAMAGE_TYPE_MENTAL:
		return GetInfoStruct()->get_mental();
	case DAMAGE_PACKET_DAMAGE_TYPE_DIVINE:
		return GetInfoStruct()->get_divine();
	case DAMAGE_PACKET_DAMAGE_TYPE_DISEASE:
		return GetInfoStruct()->get_disease();
	case DAMAGE_PACKET_DAMAGE_TYPE_POISON:
		return GetInfoStruct()->get_poison();
	default:
		return 0.0f;
	}
}

float Entity::GetDamageTypeResistPercentage(int8 damage_type) {
	float ret = 1;

	switch(damage_type) {
	case DAMAGE_PACKET_DAMAGE_TYPE_CRUSH:
	case DAMAGE_PACKET_DAMAGE_TYPE_PIERCE:
	case DAMAGE_PACKET_DAMAGE_TYPE_SLASH: {
		Skill* skill = GetSkillByName("Defense", true);
		if(skill)
			ret += skill->current_val / 25;
		if(IsNPC())
			LogWrite(COMBAT__DEBUG, 3, "Combat", "DamageType: Crush/Pierce/Slash (%i)", damage_type, ret);
		break;
										  }
	case DAMAGE_PACKET_DAMAGE_TYPE_HEAT: {
		ret += GetInfoStruct()->get_heat() / 50;
		LogWrite(COMBAT__DEBUG, 3, "Combat", "DamageType: Heat (%i), Amt: %.2f", damage_type, ret);
		break;
										 }
	case DAMAGE_PACKET_DAMAGE_TYPE_COLD: {
		ret += GetInfoStruct()->get_cold() / 50;
		LogWrite(COMBAT__DEBUG, 3, "Combat", "DamageType: Cold (%i), Amt: %.2f", damage_type, ret);
		break;
										 }
	case DAMAGE_PACKET_DAMAGE_TYPE_MAGIC: {
		ret += GetInfoStruct()->get_magic() / 50;
		LogWrite(COMBAT__DEBUG, 3, "Combat", "DamageType: Magic (%i), Amt: %.2f", damage_type, ret);
		break;
										  }
	case DAMAGE_PACKET_DAMAGE_TYPE_MENTAL: {
		ret += GetInfoStruct()->get_mental() / 50;
		LogWrite(COMBAT__DEBUG, 3, "Combat", "DamageType: Mental (%i), Amt: %.2f", damage_type, ret);
		break;
										   }
	case DAMAGE_PACKET_DAMAGE_TYPE_DIVINE: {
		ret += GetInfoStruct()->get_divine() / 50;
		LogWrite(COMBAT__DEBUG, 3, "Combat", "DamageType: Divine (%i), Amt: %.2f", damage_type, ret);
		break;
										   }
	case DAMAGE_PACKET_DAMAGE_TYPE_DISEASE: {
		ret += GetInfoStruct()->get_disease() / 50;
		LogWrite(COMBAT__DEBUG, 3, "Combat", "DamageType: Disease (%i), Amt: %.2f", damage_type, ret);
		break;
											}
	case DAMAGE_PACKET_DAMAGE_TYPE_POISON: {
		ret += GetInfoStruct()->get_poison() / 50;
		LogWrite(COMBAT__DEBUG, 3, "Combat", "DamageType: Poison (%i), Amt: %.2f", damage_type, ret);
		break;
										   }
	case DAMAGE_PACKET_DAMAGE_TYPE_FOCUS: {
	   ret = 0.0f;
		break;
										  }
	}

	return ret;
}

Skill* Entity::GetSkillByWeaponType(int8 type, int8 damage_type, bool update) {
	if(type == DAMAGE_PACKET_TYPE_RANGE_DAMAGE) {
		return GetSkillByName("Ranged", update);
	}
	switch(damage_type) {
	case DAMAGE_PACKET_DAMAGE_TYPE_SLASH: // slash
		return GetSkillByName("Slashing", update);
	case DAMAGE_PACKET_DAMAGE_TYPE_CRUSH: // crush
		return GetSkillByName("Crushing", update);
	case DAMAGE_PACKET_DAMAGE_TYPE_PIERCE: // pierce
		return GetSkillByName("Piercing", update);
	case DAMAGE_PACKET_DAMAGE_TYPE_HEAT:
	case DAMAGE_PACKET_DAMAGE_TYPE_COLD:
	case DAMAGE_PACKET_DAMAGE_TYPE_MAGIC:
	case DAMAGE_PACKET_DAMAGE_TYPE_MENTAL:
	case DAMAGE_PACKET_DAMAGE_TYPE_DIVINE:
	case DAMAGE_PACKET_DAMAGE_TYPE_DISEASE:
	case DAMAGE_PACKET_DAMAGE_TYPE_POISON:
		return GetSkillByName("Disruption", update);
	case DAMAGE_PACKET_DAMAGE_TYPE_FOCUS:
		return GetSkillByName("Focus", update);
	}

	return 0;
}

bool Entity::DamageSpawn(Entity* victim, int8 type, int8 damage_type, int32 low_damage, int32 high_damage, const char* spell_name, int8 crit_mod, bool is_tick, bool no_calcs, bool ignore_attacker, bool take_power, LuaSpell* spell, bool skip_check_wards, bool is_melee_spawn) {
	if(spell) {
		spell->is_damage_spell = true;
	}
	
	bool has_damaged = false;
	
	if(!victim || !victim->Alive() || victim->GetHP() == 0)
		return false;

	// an NPC's damage never lands on (nor aggroes) an NPC it may not fight
	if(!ignore_attacker && !NPCMayHarm(victim))
		return false;
	
	int8 hit_result = 0;
	int16 blow_type = 0;
	sint32 damage = 0;
	bool crit = false;

	if(low_damage > high_damage)
		high_damage = low_damage;
	if(low_damage == high_damage)
		damage = low_damage;
	else
		 damage = MakeRandomInt(low_damage, high_damage);

	if(!no_calcs) {
		//this can be simplified by taking out the / 2, but I wanted the damage to be more consistent
		//damage = (rand()%((int)(high_damage/2-low_damage/2) + low_damage/2)) + (rand()%((int)(high_damage/2-low_damage/2) + low_damage/2)); 
		//damage = (rand()%((int)(high_damage-low_damage) + low_damage)) + (rand()%((int)(high_damage-low_damage) + low_damage)); 

		// Weapon Damage Bonus (685): flat amount added to each weapon swing (melee and ranged auto-attack),
		// before the DPS and stat multipliers. Negative values (Rock Skin) can bring a swing down to 0.
		if (type == DAMAGE_PACKET_TYPE_SIMPLE_DAMAGE || type == DAMAGE_PACKET_TYPE_SIMPLE_CRIT_DMG || type == DAMAGE_PACKET_TYPE_RANGE_DAMAGE) {
			float weapon_damage_bonus = GetStat(ITEM_STAT_WEAPONDAMAGEBONUS);
			if (weapon_damage_bonus != 0.0f) {
				damage = (sint32)((float)damage + weapon_damage_bonus);
				if (damage < 0)
					damage = 0;
			}
		}

		//DPS mod is only applied to auto attacks
		if (type == DAMAGE_PACKET_TYPE_SIMPLE_DAMAGE || type == DAMAGE_PACKET_TYPE_RANGE_DAMAGE) {
			if(info_struct.get_dps_multiplier() != 0.0f) {
				damage *= (info_struct.get_dps_multiplier());
			}

			// players: STR percent bonus on auto-attack, melee and ranged
			if(IsPlayer()) {
				damage = (sint32)((float)damage * (1.0f + GetStatDamageBonus(info_struct.get_str())));
			}
		}
		//Potency and ability mod is only applied to spells/CAs
		else { 
			damage = CalculateDamageAmount(victim, damage, type, damage_type, spell);
		}

		if(!crit_mod || crit_mod == 1){
			//force crit if crit_mod == 1
			if(crit_mod == 1)
				crit = true;

			// Crit Roll
			else {
				float melee_crit_chance = 0.0f;
				if (type == DAMAGE_PACKET_TYPE_SIMPLE_DAMAGE || type == DAMAGE_PACKET_TYPE_RANGE_DAMAGE || damage_type <= DAMAGE_PACKET_DAMAGE_TYPE_PIERCE) {
					MStats.lock();
					melee_crit_chance = stats[ITEM_STAT_MELEECRITCHANCE];
					MStats.unlock();
				}
				victim->MStats.lock();
				float chance = max((float)0, (info_struct.get_crit_chance() + melee_crit_chance - victim->stats[ITEM_STAT_CRITAVOIDANCE]));
				victim->MStats.unlock();
				if (MakeRandomFloat(0, 100) <= chance)
					crit = true;
			}
			if(crit){
				//Apply total crit multiplier with crit bonus
				if(info_struct.get_crit_bonus() > 0)
					damage *= (1.3 + (info_struct.get_crit_bonus() / 100));
				else
					damage *= 1.3;

				// Change packet type to crit
				if (type == DAMAGE_PACKET_TYPE_SIMPLE_DAMAGE)
					type = DAMAGE_PACKET_TYPE_SIMPLE_CRIT_DMG;
				else if (type == DAMAGE_PACKET_TYPE_SPELL_DAMAGE)
					type = DAMAGE_PACKET_TYPE_SPELL_CRIT_DMG;
			}
		}

		if((type == DAMAGE_PACKET_TYPE_SIMPLE_DAMAGE || type == DAMAGE_PACKET_TYPE_SIMPLE_CRIT_DMG || type == DAMAGE_PACKET_TYPE_RANGE_DAMAGE) && victim->IsEntity()) {
			int16 effective_level_attacker = GetInfoStruct()->get_effective_level() != 0 ? GetInfoStruct()->get_effective_level() : GetLevel();
			float mit_percentage = ((Entity*)victim)->CalculateMitigation(type, damage_type, effective_level_attacker, (IsPlayer() && victim->IsPlayer()));
			sint32 damage_to_reduce = (damage * mit_percentage);
			if(damage_to_reduce > damage)
				damage = 0;
			else
				damage -= damage_to_reduce;

		}

		// DMG_MELEE (313) on the victim: percent of physical damage (slash, crush, pierce) taken off, after
		// mitigation, for auto-attacks and combat arts alike (defensive stances: "Reduces physical damage
		// done to caster by 5%"). Capped at 75%; a negative value raises the damage taken.
		if (damage > 0 && damage_type <= DAMAGE_PACKET_DAMAGE_TYPE_PIERCE) {
			float physical_reduction = victim->GetStat(ITEM_STAT_DMG_MELEE);
			if (physical_reduction != 0.0f) {
				if (physical_reduction > 75.0f)
					physical_reduction = 75.0f;
				if (physical_reduction < -100.0f)
					physical_reduction = -100.0f;
				damage = (sint32)((float)damage * (1.0f - physical_reduction / 100.0f));
				if (damage < 0)
					damage = 0;
			}
		}
	}

	// UNDEAD_DAMAGE_TAKEN (750) on the victim: percent more damage taken from an undead attacker (melee, ranged,
	// spells, procs and ticks alike), at most double
	if (damage > 0 && !take_power && !ignore_attacker && victim != this) {
		float undead_damage_taken = 0.0f;
		victim->MStats.lock();
		std::map<int16, float>::iterator undead_itr = victim->stats.find(ITEM_STAT_UNDEAD_DAMAGE_TAKEN);
		if (undead_itr != victim->stats.end())
			undead_damage_taken = undead_itr->second;
		victim->MStats.unlock();

		if (undead_damage_taken > 0.0f && race_types_list.GetRaceBaseType(GetModelType()) == UNDEAD) {
			if (undead_damage_taken > 100.0f)
				undead_damage_taken = 100.0f;
			damage = (sint32)((float)damage * (1.0f + undead_damage_taken / 100.0f));
		}
	}

	bool useWards = false;

	if(damage <= 0){
		hit_result = DAMAGE_PACKET_RESULT_NO_DAMAGE;
		damage = 0;
		
		if(victim->IsNPC() && victim->GetHP() > 0)
			((Entity*)victim)->AddHate(this, damage);
	}
	else{
		hit_result = DAMAGE_PACKET_RESULT_SUCCESSFUL;
		sint32 return_damage = 0;
		if(GetZone()->CallSpawnScript(victim, SPAWN_SCRIPT_HEALTHCHANGED, this, 0, false, damage, &return_damage) && return_damage != 0)
		{
			// anything not 0 (no return) becomes considered 'immune' to the damage
			if(return_damage < 0) {
				damage = 0;
				hit_result = DAMAGE_PACKET_RESULT_NO_DAMAGE;
			}
			else if(return_damage != 0) {
				// otherwise we use what was given back to us (either less or greater)
				damage = return_damage;
			}
		}
		
		if(victim->IsNPC() && victim->GetHP() > 0)
			((Entity*)victim)->AddHate(this, damage);
		
		if(damage) {
			int32 prevDmg = damage;
			if(!skip_check_wards)
				damage = victim->CheckWards(this, damage, damage_type);

			if (damage < (sint64)prevDmg)
				useWards = true;
			if(damage > 0 && spell) {
				has_damaged = true;
				spell->has_damaged = true;
			}
			if(take_power) {
				sint32 curPower = victim->GetPower();
				if(curPower < damage)
					curPower = 0;
				else
					curPower -= damage;
				victim->SetPower(curPower);
			}
			else {
				victim->TakeDamage(damage);
			}
			victim->CheckProcs(PROC_TYPE_DAMAGED, this);

			// "when hit" procs fire for any attacker; only the hit statistics are player-only.
			// A proc may kill or despawn this attacker: spawns are deleted later through the
			// zone's pending-delete list, and DamageSpawn returns early on a dead victim, so
			// `this` stays valid for the rest of this call.
			switch (damage_type) {
			case DAMAGE_PACKET_DAMAGE_TYPE_SLASH:
			case DAMAGE_PACKET_DAMAGE_TYPE_CRUSH:
			case DAMAGE_PACKET_DAMAGE_TYPE_PIERCE:
				if (IsPlayer() && ((Player*)this)->GetPlayerStatisticValue(STAT_PLAYER_HIGHEST_MELEE_HIT) < damage)
					((Player*)this)->UpdatePlayerStatistic(STAT_PLAYER_HIGHEST_MELEE_HIT, damage, true);
				victim->CheckProcs(PROC_TYPE_DAMAGED_MELEE, this);
				break;
			case DAMAGE_PACKET_DAMAGE_TYPE_HEAT:
			case DAMAGE_PACKET_DAMAGE_TYPE_COLD:
			case DAMAGE_PACKET_DAMAGE_TYPE_MAGIC:
			case DAMAGE_PACKET_DAMAGE_TYPE_MENTAL:
			case DAMAGE_PACKET_DAMAGE_TYPE_DIVINE:
			case DAMAGE_PACKET_DAMAGE_TYPE_DISEASE:
			case DAMAGE_PACKET_DAMAGE_TYPE_POISON:
				if (IsPlayer() && ((Player*)this)->GetPlayerStatisticValue(STAT_PLAYER_HIGHEST_MAGIC_HIT) < damage)
					((Player*)this)->UpdatePlayerStatistic(STAT_PLAYER_HIGHEST_MAGIC_HIT, damage, true);
				victim->CheckProcs(PROC_TYPE_DAMAGED_MAGIC, this);
				break;
			}
		}
	}

	Entity* attacker = nullptr;
	if(!ignore_attacker)
		attacker = this;
	if (damage > 0) {
		// type stays the ranged type for the rules below (kill, mitigation); only the packet shows the crit
		int8 packet_type = (crit && type == DAMAGE_PACKET_TYPE_RANGE_DAMAGE) ? DAMAGE_PACKET_TYPE_RANGE_CRIT_DMG : type;
		GetZone()->SendDamagePacket(attacker, victim, packet_type, hit_result, damage_type, damage, spell_name);
		if (IsStealthed() || IsInvis())
			CancelAllStealth();

		if (victim->IsEntity())
			((Entity*)victim)->CheckInterruptSpell(this);
	}
	else if (useWards)
	{
		GetZone()->SendDamagePacket(attacker, victim, DAMAGE_PACKET_TYPE_SIMPLE_DAMAGE, DAMAGE_PACKET_RESULT_NO_DAMAGE, damage_type, 0, spell_name);
	}

	if (victim->GetHP() <= 0 && !victim->TryDeathSave(this))
		KillSpawn(victim, type, damage_type, blow_type, is_melee_spawn);
	else {
		victim->CheckProcs(PROC_TYPE_DEFENSIVE, this);
		if (spell_name)
			victim->CheckProcs(PROC_TYPE_MAGICAL_DEFENSIVE, this);
		else
			victim->CheckProcs(PROC_TYPE_PHYSICAL_DEFENSIVE, this);
	}
	if(spell)
		spell->crit = crit;
	return has_damaged;
}

float Entity::CalculateMitigation(int8 type, int8 damage_type, int16 effective_level_attacker, bool for_pvp) {
	int16 effective_level_victim = GetInfoStruct()->get_effective_level() != 0 ? GetInfoStruct()->get_effective_level() : GetLevel();

	int32 mit_to_use = 0;
	switch(type) {
	
		case DAMAGE_PACKET_TYPE_SIMPLE_DAMAGE:
		case DAMAGE_PACKET_TYPE_SIMPLE_CRIT_DMG:
		case DAMAGE_PACKET_TYPE_RANGE_DAMAGE:
			mit_to_use = GetInfoStruct()->get_cur_mitigation();
		break;
		
	}
	
	switch(damage_type) {
			case DAMAGE_PACKET_DAMAGE_TYPE_SLASH:
				mit_to_use += GetInfoStruct()->get_mitigation_skill1(); // slash
			break;
			case DAMAGE_PACKET_DAMAGE_TYPE_PIERCE:
				mit_to_use += GetInfoStruct()->get_mitigation_skill2(); // pierce
			break;
			case DAMAGE_PACKET_DAMAGE_TYPE_CRUSH:
				mit_to_use += GetInfoStruct()->get_mitigation_skill3(); // crush
			break;
			case DAMAGE_PACKET_DAMAGE_TYPE_FOCUS:
				return 0.0f; // focus cannot be mitigated, just break out of this now
			break;
			default:
			// do nothing
			break;
	}
	
	if(for_pvp) {
		mit_to_use += effective_level_victim * rule_manager.GetZoneRule(GetZoneID(), R_Combat, MitigationLevelEffectivenessMax)->GetInt32();
	}

	return CalculateMitigationPercent(mit_to_use, effective_level_attacker, for_pvp);
}

float Entity::CalculateMitigationPercent(int32 mit_to_use, int16 effective_level_attacker, bool for_pvp) {
	int16 effective_level_victim = GetInfoStruct()->get_effective_level() != 0 ? GetInfoStruct()->get_effective_level() : GetLevel();
	if(effective_level_victim < 1)
		effective_level_victim = 1;
	// no attacker level (character sheet): rate it against an equal-level attacker
	if(effective_level_attacker < 1)
		effective_level_attacker = effective_level_victim;

	if(mit_to_use < 0)
		mit_to_use = 0;

	int32 effective_mit_cap = effective_level_victim * rule_manager.GetZoneRule(GetZoneID(), R_Combat, EffectiveMitigationCapLevel)->GetInt32();
	float max_mit = (float)GetInfoStruct()->get_max_mitigation();
	if(max_mit == 0.0f)
		max_mit = effective_level_victim * 100.0f;

	if(mit_to_use > effective_mit_cap) {
		mit_to_use = effective_mit_cap;
	}
	float level_diff = ((float)effective_level_victim / (float)effective_level_attacker);
	float level_diff_max = rule_manager.GetZoneRule(GetZoneID(), R_Combat, MitigationLevelEffectivenessMax)->GetFloat();
	float level_diff_min = rule_manager.GetZoneRule(GetZoneID(), R_Combat, MitigationLevelEffectivenessMin)->GetFloat();
	if(level_diff > level_diff_max) {
		level_diff = level_diff_max;
	}
	else if(level_diff < level_diff_min) {
		level_diff = level_diff_min;
	}
	float mit_percentage = ((float)mit_to_use / max_mit) * level_diff;
	
	if(!for_pvp && mit_percentage > rule_manager.GetZoneRule(GetZoneID(), R_Combat, MaxMitigationAllowed)->GetFloat()) {
		mit_percentage = rule_manager.GetZoneRule(GetZoneID(), R_Combat, MaxMitigationAllowed)->GetFloat();
	}
	else if(for_pvp && mit_percentage > rule_manager.GetZoneRule(GetZoneID(), R_Combat, MaxMitigationAllowedPVP)->GetFloat()) {
		mit_percentage = rule_manager.GetZoneRule(GetZoneID(), R_Combat, MaxMitigationAllowedPVP)->GetFloat();
	} 
	
	return mit_percentage;
}

void Entity::AddHate(Entity* attacker, sint32 hate, bool ignore_pet_behavior) {
	if(!attacker || GetHP() <= 0 || attacker->GetHP() <= 0)
		return;
	
	if(IsInSpawnGroup(attacker))
		return; // can't aggro your own members
	
	// If a players pet and protect self is off
	if (!ignore_pet_behavior && IsPet() && ((NPC*)this)->GetOwner() && ((NPC*)this)->GetOwner()->IsPlayer() && ((((Player*)((NPC*)this)->GetOwner())->GetInfoStruct()->get_pet_behavior() & 2) == 0))
		return;

	// a player's pet told to back off takes no hate at all until its owner's next pet order
	if (IsPet() && IsNPC() && ((NPC*)this)->IsPetBackedOff() && ((NPC*)this)->GetOwner() && ((NPC*)this)->GetOwner()->IsPlayer())
		return;

	hate = attacker->CalculateHateAmount(this, hate);

	// Threat transfer: the transferred share goes to the transfer target and comes off the attacker.
	// It is added straight to the brain so it is not scaled again by the transfer target's hate
	// modifiers and can't loop through the transfer target's own threat transfer.
	Entity* transfer_target = nullptr;
	sint32 transferred_hate = 0;
	ThreatTransfer* transfer = attacker->GetThreatTransfer();
	if (transfer && hate > 0 && GetZone()) {
		Spawn* transfer_spawn = GetZone()->GetSpawnByID(transfer->Target);
		if (transfer_spawn && transfer_spawn != attacker && transfer_spawn != this && transfer_spawn->IsEntity() && transfer_spawn->Alive()) {
			float pct = transfer->Amount;
			if (pct > 100.0f)
				pct = 100.0f;
			if (pct > 0.0f) {
				transfer_target = (Entity*)transfer_spawn;
				transferred_hate = (sint32)((float)hate * (pct / 100.0f));
				hate -= transferred_hate;
			}
		}
	}

	if (IsNPC() && ((NPC*)this)->Brain()) {
		LogWrite(COMBAT__DEBUG, 3, "Combat", "Add NPC_AI Hate: Victim '%s', Attacker '%s', Hate: %i", GetName(), attacker->GetName(), hate);
		((NPC*)this)->Brain()->AddHate(attacker, hate);
		if (transfer_target && transferred_hate > 0) {
			LogWrite(COMBAT__DEBUG, 3, "Combat", "Threat transfer: Victim '%s', from '%s' to '%s', Hate: %i", GetName(), attacker->GetName(), transfer_target->GetName(), transferred_hate);
			((NPC*)this)->Brain()->AddHate(transfer_target, transferred_hate);
		}
		int8 loot_state = ((NPC*)this)->GetLockedNoLoot();
		// if encounter size is 0 then add the attacker to the encounter
		if ((loot_state != ENCOUNTER_STATE_BROKEN && ((NPC*)this)->Brain()->GetEncounterSize() == 0)) {
			((NPC*)this)->Brain()->AddToEncounter(attacker);
			AddTargetToEncounter(attacker);
		}
	}

	// If pet is adding hate add some to the pets owner as well
	if (attacker->IsNPC() && ((NPC*)attacker)->IsPet())
		AddHate(((NPC*)attacker)->GetOwner(), 1);

	// If player and player has a pet and protect master is set add hate to the pet
	if (IsPlayer() && HasPet() && (((Player*)this)->GetInfoStruct()->get_pet_behavior() & 1)) {
		// If we have a combat pet add hate to it
		if (((Player*)this)->GetPet())
			AddHate(((Player*)this)->GetPet(), 1);
		if (((Player*)this)->GetCharmedPet())
			AddHate(((Player*)this)->GetCharmedPet(), 1);
	}

	// If this spawn has a spawn group then add the attacker to the hate list of the other
	// group members if not already in their list (not a feigned attacker: its DoTs don't link the encounter)
	if (HasSpawnGroup() && !attacker->IsFeigned()) {
		vector<Spawn*>* group = GetSpawnGroup();
		vector<Spawn*>::iterator itr;
		for (itr = group->begin(); itr != group->end(); itr++) {
			if (!(*itr)->IsNPC())
				continue;
			NPC* spawn = (NPC*)(*itr);
			if (spawn->Brain()->GetHate(attacker) == 0)
				spawn->Brain()->AddHate(attacker, 1);
		}
		safe_delete(group);
	}
}

bool Entity::CheckFizzleSpell(LuaSpell* spell) {
	if(!spell || !rule_manager.GetZoneRule(GetZoneID(), R_Spells, EnableFizzleSpells)->GetInt8()
	|| spell->spell->GetSpellData()->can_fizzle == false)
		return false;

	float fizzleMaxSkill = rule_manager.GetZoneRule(GetZoneID(), R_Spells, FizzleMaxSkill)->GetFloat();
	float baseFizzle = rule_manager.GetZoneRule(GetZoneID(), R_Spells, DefaultFizzleChance)->GetFloat()/100.0f; // 10%
	float skillObtained = rule_manager.GetZoneRule(GetZoneID(), R_Spells, FizzleDefaultSkill)->GetFloat(); // default of .2f so we don't go over the threshold if no skill
	Skill* skill = GetSkillByID(spell->spell->GetSpellData()->mastery_skill, false);
	if(skill && spell->spell->GetSpellData()->min_class_skill_req > 0)
	{
		float skillObtained = skill->current_val / spell->spell->GetSpellData()->min_class_skill_req;
		if(skillObtained > fizzleMaxSkill) // 120% over the skill value
		{
			skillObtained = fizzleMaxSkill;
		}
			
		baseFizzle = (fizzleMaxSkill - skillObtained) * baseFizzle;

		float totalSuccessChance = 1.0f - baseFizzle;

		float randResult = MakeRandomFloat(0.0f, 1.0f);
		if(randResult > totalSuccessChance)
			return true;
	}

	return false;
}

bool Entity::CastsWithoutInterrupts() {
	if(!IsPlayer() || !rule_manager.GetZoneRule(GetZoneID(), R_Spells, NoInterruptFightersBards)->GetBool())
		return false;

	int8 adventure_class = GetAdventureClass();
	if(adventure_class >= FIGHTER && adventure_class <= PALADIN)
		return true;

	return adventure_class >= BARD && adventure_class <= DIRGE;
}

bool Entity::CheckInterruptSpell(Entity* attacker) {
	if(!IsCasting())
		return false;

	Spell* spell = GetZone()->GetSpell(this);
	if(!spell || spell->GetSpellData()->interruptable == 0)
		return false;

	if(GetInfoStruct()->get_no_interrupt())
		return false;

	if(CastsWithoutInterrupts())
		return false;
		
	//originally base of 30 percent chance to continue casting if attacked
	//modified to 50% and added global rule, 30% was too small at starting levels
	int8 percent = rule_manager.GetZoneRule(GetZoneID(), R_Spells, NoInterruptBaseChance)->GetInt32();

	float focus_skill_with_bonus = CalculateSkillWithBonus("Focus", ITEM_STAT_FOCUS, true);

	percent += ((1 + focus_skill_with_bonus)/6);
	
	if(MakeRandomInt(1, 100) > percent) {
		LogWrite(COMBAT__DEBUG, 0, "Combat", "'%s' interrupted spell for '%s': %i%%", attacker->GetName(), GetName(), percent);
		GetZone()->Interrupted(this, attacker, SPELL_ERROR_INTERRUPTED);
		return true;
	}

	LogWrite(COMBAT__DEBUG, 0, "Combat", "'%s' failed to interrupt spell for '%s': %i%%", attacker->GetName(), GetName(), percent);
	return false;
}

void Entity::KillSpawn(Spawn* dead, int8 type, int8 damage_type, int16 kill_blow_type, bool is_melee_spawn) {
	if(!dead)
		return;

	if (IsPlayer()) { // old clients do not support WS_EnterCombat, uses activity_status in spawn info
		Client* client = ((Player*)this)->GetClient();
		if(client && client->GetVersion() > 561) {
			PacketStruct* packet = configReader.getStruct("WS_EnterCombat", client->GetVersion());
			if (packet) {
				client->QueuePacket(packet->serialize());
			}
			safe_delete(packet);
		}

		((Player*)this)->StopCombat(0);
	}

	if (IsPlayer() && dead->IsEntity())
		GetZone()->GetSpellProcess()->KillHOBySpawnID(dead->GetID(), dead);

	/* just for sake of not knowing if we are in a read lock, write lock, or no lock
	**  say spawnlist is locked (DismissPet arg 3 true), which means RemoveSpawn will remove the id from the spawn_list outside of the potential lock
	*/
	if (dead->IsPet() && ((NPC*)dead)->GetOwner())
		((NPC*)dead)->GetOwner()->DismissPet((NPC*)dead, true, true);
	else if (dead->IsEntity()) {
		// remove all pets for this entity
		((Entity*)dead)->DismissAllPets(false, true);
	}

	if (IsCasting())
		GetZone()->Interrupted(this, dead, SPELL_ERROR_NOT_ALIVE);

	LogWrite(COMBAT__DEBUG, 3, "Combat", "Killing '%s'", dead->GetName());

	// Kill movement for the dead npc so the corpse doesn't move
	GetZone()->movementMgr->StopNavigation((Entity*)dead);
	dead->ClearRunningLocations();
	dead->CalculateRunningLocation(true);

	GetZone()->KillSpawn(is_melee_spawn, dead, this, true, type, damage_type, kill_blow_type);
}

void Entity::HandleDeathExperienceDebt(Spawn* killer)
{
	if(!IsPlayer())
		return;

	float ruleDebt = 0.0f;
	
	if(killer && killer->IsPlayer())
		ruleDebt = rule_manager.GetZoneRule(GetZoneID(), R_Combat, PVPDeathExperienceDebt)->GetFloat()/100.0f;
	else
		ruleDebt = rule_manager.GetZoneRule(GetZoneID(), R_Combat, DeathExperienceDebt)->GetFloat()/100.0f;

	if(ruleDebt > 0.0f)
	{
		bool groupDebt = rule_manager.GetZoneRule(GetZoneID(), R_Combat, GroupExperienceDebt)->GetBool();
		if(groupDebt && ((Player*)this)->GetGroupMemberInfo())
		{
			world.GetGroupManager()->GroupLock(__FUNCTION__, __LINE__);
			PlayerGroup* group = world.GetGroupManager()->GetGroup(((Player*)this)->GetGroupMemberInfo()->group_id);
			if (group)
			{
				group->MGroupMembers.readlock(__FUNCTION__, __LINE__);
				deque<GroupMemberInfo*>* members = group->GetMembers();

				int32 size = members->size();
				float xpDebtPerMember = ruleDebt/(float)size;
				deque<GroupMemberInfo*>::iterator itr;
				for (itr = members->begin(); itr != members->end(); itr++) {
					GroupMemberInfo* gmi = *itr;
					if (gmi->client && gmi->client->GetPlayer()) {
						gmi->client->GetPlayer()->GetInfoStruct()->set_xp_debt(gmi->client->GetPlayer()->GetInfoStruct()->get_xp_debt()+xpDebtPerMember);
						gmi->client->GetPlayer()->SetCharSheetChanged(true);
					}
				}
				group->MGroupMembers.releasereadlock(__FUNCTION__, __LINE__);
			}
			world.GetGroupManager()->ReleaseGroupLock(__FUNCTION__, __LINE__);
		}
		else
		{
			((Player*)this)->GetInfoStruct()->set_xp_debt(((Player*)this)->GetInfoStruct()->get_xp_debt()+ruleDebt);
			((Player*)this)->SetCharSheetChanged(true);
		}
	}
}

void Entity::ProcessCombat() {
	// This is a virtual function so when a NPC calls this it will use the NPC::ProcessCombat() version
	// and a player will use the Player::ProcessCombat() version, leave this function blank.
}

void NPC::ProcessCombat() {
	MBrain.writelock(__FUNCTION__, __LINE__);
	// Check to see if it is time to call the AI again
	if (m_brain && GetHP() > 0 && Timer::GetCurrentTime2() >= (m_brain->LastTick() + m_brain->Tick())) {
		// Probably never want to use the following log, will spam the console for every NPC in a zone 4 times a second
		//LogWrite(NPC_AI__DEBUG, 9, "NPC_AI", "%s is thinking...", GetName());
		m_brain->Think();
		// Set the time for when the brain was last called
		m_brain->SetLastTick(Timer::GetCurrentTime2());
	}
	MBrain.releasewritelock(__FUNCTION__, __LINE__);
}

bool Player::IsAllyForCombat(Spawn* spawn) {
	if (!spawn)
		return false;
	if (spawn->IsPlayer())
		return true;
	if (spawn->IsNPC() && spawn->IsPet()) {
		Entity* owner = ((NPC*)spawn)->GetOwner();
		return owner && owner->IsPlayer();
	}
	return false;
}

void Player::ProcessCombat() {
	if (GetClient() && (GetClient()->IsZoning() || GetClient()->IsReloadingZone() || !GetClient()->IsReadyForUpdates()))
		return;
	
	// if not in combat OR casting a spell OR feared return out (a daze stops combat arts, not auto-attack)
	if (!GetZone() || !EngagedInCombat() || IsCasting() || IsFeared())
		return;

	//If no target delete combat_target and return out
	Spawn* Target = GetZone()->GetSpawnByID(target, true);

	// The fight is over once no living NPC hates us and the target is gone, dead or resetting: a kill by a
	// group member, pet, DoT or script, a despawn or a leash never reaches this player's combat state otherwise.
	// With an ally (a player or a player's pet) targeted, auto-attack goes to that ally's target (see below), so
	// the fight is judged on that target: a healer or buffer who keeps the tank targeted leaves combat too.
	Spawn* fight_target = Target;
	if (Target && Target != this && IsAllyForCombat(Target))
		fight_target = Target->HasTarget() ? Target->GetTarget() : nullptr;
	bool target_done = !fight_target || fight_target == this || !fight_target->Alive() || !fight_target->IsNPC() ||
		!fight_target->appearance.attackable || IsAllyForCombat(fight_target) || ((NPC*)fight_target)->m_runningBack;
	if (target_done && !HasLivingHater(true)) {
		StopCombat(0);
		combat_target = 0;
		return;
	}

	if (!Target) {
		combat_target = 0;
		if (target > 0) {
			SetTarget(0);
		}
		return;
	}
	// If is not an entity return out
	if (!Target->IsEntity())
		return;

	// Reset combat target
	combat_target = 0;

	if (Target->HasTarget()) {
		if (Target->IsPlayer() || (Target->IsNPC() && Target->IsPet() && ((NPC*)Target)->GetOwner() && ((NPC*)Target)->GetOwner()->IsPlayer())){
			Spawn* secondary_target = Target->GetTarget();
			if (secondary_target->IsNPC() && secondary_target->appearance.attackable) {
				if (!secondary_target->IsPet() || (secondary_target->IsPet() && ((NPC*)secondary_target)->GetOwner() && ((NPC*)secondary_target)->GetOwner()->IsNPC())) {
					combat_target = secondary_target;
				}
			}
		}
	}
	
	// If combat_target wasn't set in the above if set it to the original target
	if (!combat_target)
		combat_target = Target;
	
	// this if may not be required as at the min combat_target will be Target, which we already check at the begining
	if(!combat_target)
		return;

	float distance = 0;
	distance = GetDistance(combat_target);

	// Check to see if we are doing ranged auto attacks if not check to see if we are in melee range
	if (GetRangeAttack()) {
		// We are doing ranged auto attacks
		
		//check to see if we can attack the target AND the ranged weapon is ready
		if(AttackAllowed((Entity*)combat_target, distance, true) && RangeWeaponReady()) {
			Item* weapon = 0;
			Item* ammo = 0;
			// Get the currently equiped weapon and ammo for the ranged attack
			weapon = GetEquipmentList()->GetItem(EQ2_RANGE_SLOT);
			ammo = GetAmmoFromSlot(true, true);
			LogWrite(COMBAT__DEBUG, 1, "Combat", "Weapon '%s', Ammo '%s'", ( weapon )? weapon->name.c_str() : "None", ( ammo ) ? ammo->name.c_str() : "None");

			// If weapon and ammo are both valid perform the ranged attack else send a message to the client
			if(weapon && ammo) {
				LogWrite(COMBAT__DEBUG, 1, "Combat", "Weapon: Primary, Fighter: '%s', Target: '%s', Distance: %.2f", GetName(), combat_target->GetName(), distance);
				RangeAttack(combat_target, distance, weapon, ammo);
			}
			else {
				Client* client = ((Player*)this)->GetClient();
				if (client) {
					// Need to get messages from live, made these up so the player knows what is wrong in game if weapon or ammo are not valid
					if (!ammo)
						client->SimpleMessage(CHANNEL_COLOR_YELLOW, "Out of ammo.");
					if (!weapon)
						client->SimpleMessage(CHANNEL_COLOR_YELLOW, "No ranged weapon found.");
					
				}
			}
		}
	}
	else if(distance <= rule_manager.GetZoneRule(GetZoneID(), R_Combat, MaxCombatRange)->GetFloat()) {
		// We are doing melee auto attacks and are within range

		// Check to see if we can attack the target
		if(AttackAllowed((Entity*)combat_target)) {
			// Check to see if the primary melee weapon is ready
			if(PrimaryWeaponReady()) {
				// Set the time of the last melee attack with the primary weapon and perform the melee attack with primary weapon
				SetPrimaryLastAttackTime(Timer::GetCurrentTime2());
				MeleeAttack(combat_target, distance, true);
			}
			// Check to see if the secondary weapon is ready
			if(SecondaryWeaponReady()) {
				// set the time of the last melee attack with the secondary weapon and perform the melee attack with the secondary weapon
				SetSecondaryLastAttackTime(Timer::GetCurrentTime2());
				MeleeAttack(combat_target, distance, false);
			}
		}
	}
}

void Entity::SetAttackDelay(bool primary, bool ranged) {
	float mod = CalculateAttackSpeedMod();
	bool dual_wield = IsDualWield();

	// the delays are int16 milliseconds: a 9.0 s weapon slowed by 75% (x4) would wrap to a negative delay and swing
	// every tick, so the result is capped
	auto delay = [mod](float weapon_delay) -> int16 {
		return static_cast<int16>(std::clamp(weapon_delay / mod, 1.0f, 32000.0f));
	};

	//Note: Capping all attack speed increases at 125% normal speed (from function CalculateAttackSpeedMod())
	//Add 33% longer delay if dual wielding
	if(dual_wield && ! ranged) {
		if(primary)
			SetPrimaryAttackDelay(delay(GetPrimaryWeaponDelay() * 1.33f));
		else
			SetSecondaryAttackDelay(delay(GetSecondaryWeaponDelay() * 1.33f));
	}
	else {
		if(primary)
			SetPrimaryAttackDelay(delay(GetPrimaryWeaponDelay()));
		else if(ranged)
			SetRangeAttackDelay(delay(GetRangeWeaponDelay()));
		else
			SetSecondaryAttackDelay(delay(GetSecondaryWeaponDelay()));
	}
}

float Entity::CalculateAttackSpeedMod(){
	// Haste from spells and items lands in haste; attackspeed is only set from Lua.
	// Swing rate scales with (1 + haste%): slows (negative haste) stack and lower it the same way.
	// Haste is capped at R_Combat MaxHaste (125% = delay / 2.25); slows stop at 75% so the delay never exceeds 4x.
	float aspeed = info_struct.get_haste() + info_struct.get_attackspeed();
	float max_haste = std::max(0.0f, rule_manager.GetZoneRule(GetZoneID(), R_Combat, MaxHaste)->GetFloat());
	aspeed = std::clamp(aspeed, -75.0f, max_haste);

	return 1.0f + aspeed / 100.0f;
}

void Entity::AddProc(int8 type, float chance, Item* item, LuaSpell* spell, int8 damage_type, int8 hp_ratio, bool below_health, bool target_health, bool extended_version) {
	if (type == 0) {
		LogWrite(COMBAT__ERROR, 0, "Proc", "Entity::AddProc called with an invalid type.");
		return;
	}

	if (!item && !spell) {
		LogWrite(COMBAT__ERROR, 0, "Proc", "Entity::AddProc must have a valid item or spell.");
		return;
	}

	MProcList.writelock(__FUNCTION__, __LINE__);
	Proc* proc = new Proc();
	proc->initial_caster_entity_id = GetID();
	proc->chance = chance;
	proc->item = item;
	proc->spell = spell;
	if(spell) {
		spell->has_proc = true;
	}
	if(spell && spell->spell) {
		proc->spellid = spell->spell->GetSpellID();
		if(spell->caster)
			proc->initial_caster_entity_id = spell->caster->GetID();
	}
	proc->health_ratio = hp_ratio;
	proc->below_health = below_health;
	proc->damage_type = damage_type;
	proc->target_health = target_health;
	proc->extended_version = extended_version;
	m_procList[type].push_back(proc);
	MProcList.releasewritelock(__FUNCTION__, __LINE__);
}

void Entity::RemoveProc(Item* item, LuaSpell* spell) {
	if (!item && !spell) {
		LogWrite(COMBAT__ERROR, 0, "Proc", "Entity::RemoveProc must have a valid item or spell.");
		return;
	}

	MProcList.writelock(__FUNCTION__, __LINE__);
	map<int8, vector<Proc*> >::iterator proc_itr;
	vector<Proc*>::iterator itr;
	for (proc_itr = m_procList.begin(); proc_itr != m_procList.end(); proc_itr++) {
		itr = proc_itr->second.begin();
		while (itr != proc_itr->second.end()) {
			Proc* proc = *itr;

			if ((item && proc->item == item) || (spell && proc->spell == spell)) {
				itr = proc_itr->second.erase(itr);
				safe_delete(proc);
			}
			else
				itr++;
		}
	}
	MProcList.releasewritelock(__FUNCTION__, __LINE__);
}

bool Entity::CastProc(Proc* proc, int8 type, Spawn* target) {
	lua_State* state = 0;
	bool item_proc = false;
	int8 num_args = 3;
	Mutex* mutex = 0;
	if (proc->spell) {
		state = proc->spell->state;
	}
	else if (proc->item) {
		state = lua_interface->GetItemScript(proc->item->GetItemScript(), true, true);
		item_proc = true;
	}
	
	if (!state) {
		LogWrite(COMBAT__ERROR, 0, "Proc", "No valid lua_State* found");
		return false;
	}
	
	// a proc never waits long on a script the zone's other thread is running: both threads waiting on each
	// other's spell would hang the zone, so after PROC_SCRIPT_LOCK_WAIT_MS this proc is dropped instead
	SpellScriptLock script_lock(item_proc ? nullptr : proc->spell, PROC_SCRIPT_LOCK_WAIT_MS);
	if (!item_proc && proc->spell && !script_lock.Locked()) {
		LogWrite(COMBAT__ERROR, 0, "Proc", "Dropped proc type %u of spell %u on %s: its script stayed busy on another thread for %u ms",
				type, proc->spell->spell ? proc->spell->spell->GetSpellID() : 0, GetName(), PROC_SCRIPT_LOCK_WAIT_MS);
		return false;
	}

	if(item_proc) {
		mutex = lua_interface->GetItemScriptMutex(proc->item->GetItemScript());
	}
	
	if(mutex)
		mutex->readlock(__FUNCTION__, __LINE__);

	if(proc->extended_version) {
		lua_getglobal(state, "proc_ext");
	}
	else {
		lua_getglobal(state, "proc");
	}
	LogWrite(COMBAT__DEBUG, 0, "Proc", "CastProc%s ProcType %u for Caster/Entity %s, Target %s, spell %i tier %i, item script %s", proc->extended_version ? "Ext" : "", type, GetName(), (target != nullptr) ? target->GetName() : "MISSING_TARGET", 
										(proc->spell != nullptr) ? proc->spell->spell->GetSpellID() : -1, (proc->spell != nullptr) ? proc->spell->spell->GetSpellTier() : -1,
										(proc->item != nullptr) ? proc->item->GetItemScript() : "NO_ITEM");
	
	if (lua_isfunction(state, lua_gettop(state))) {
		if (type == PROC_TYPE_DEATH_SAVE)
			death_save_proc_cast = true;
		if (item_proc) {
			num_args++;
			lua_interface->SetItemValue(state, proc->item);
		}

		lua_interface->SetSpawnValue(state, this);
		lua_interface->SetSpawnValue(state, target);
		lua_interface->SetInt32Value(state, type);
		
		if(proc->extended_version) {
			lua_interface->SetInt32Value(state, proc->damage_type);
			
			Spawn* initial_caster = nullptr;
			
			if(proc->initial_caster_entity_id)
				initial_caster = GetZone()->GetSpawnByID(proc->initial_caster_entity_id);
			
			if(!initial_caster)
				initial_caster = this;
			
			lua_interface->SetSpawnValue(state, initial_caster);
		}

		/*
		Add spell data from db in case of a spell proc here...
		*/
		if (!item_proc) {
			// Append spell data to the param list
			vector<LUAData*>* data = proc->spell->spell->GetLUAData();
			for(int32 i = 0; i < data->size(); i++) {
				switch(data->at(i)->type) {
				case 0:{
					lua_interface->SetSInt32Value(proc->spell->state, data->at(i)->int_value);
					break;
					   }
				case 1:{
					lua_interface->SetFloatValue(proc->spell->state, data->at(i)->float_value);
					break;
					   }
				case 2:{
					lua_interface->SetBooleanValue(proc->spell->state, data->at(i)->bool_value);
					break;
					   }
				case 3:{
					lua_interface->SetStringValue(proc->spell->state, data->at(i)->string_value.c_str());
					break;
					   }
				default:{
					LogWrite(SPELL__ERROR, 0, "Spell", "Error: Unknown LUA Type '%i' in Entity::CastProc for Spell '%s'", (int)data->at(i)->type, proc->spell->spell->GetName());
					return false;
						}
				}
				num_args++;
			}
		}

		int call_result = 0;
		{
			// what the proc casts costs the caster nothing; the guard ends with this block
			LuaFreeCastCall free_cast_call(state, LuaFreeCastCall::PROC);
			call_result = lua_pcall(state, num_args, 0, 0);
		}

		if (call_result != 0) {
			LogWrite(COMBAT__ERROR, 0, "Proc", "Unable to call the proc function for spell %i tier %i, item script %s",
					(proc->spell != nullptr) ? (int)proc->spell->spell->GetSpellID() : -1, (proc->spell != nullptr) ? (int)proc->spell->spell->GetSpellTier() : -1,
					(proc->item != nullptr) ? proc->item->GetItemScript() : "NO_ITEM");
			lua_pop(state, 1);
			if(mutex)
				mutex->releasereadlock(__FUNCTION__, __LINE__);
			if(item_proc)
				lua_interface->UseItemScript(proc->item->GetItemScript(), state, false);
			return false;
		}
	}
	else if(state) {
		lua_pop(state, 1);
	}
	lua_interface->ResetFunctionStack(state);
	if(mutex)
		mutex->releasereadlock(__FUNCTION__);
	if(item_proc)
		lua_interface->UseItemScript(proc->item->GetItemScript(), state, false);
	return true;
}

bool Entity::TryDeathSave(Spawn* attacker) {
	ZoneServer* zone = GetZone();
	// GetSpawnType() 3 = already killed (ZoneServer::KillSpawn sets it)
	if (in_death_save || GetHP() > 0 || !zone || GetSpawnType() == 3 || zone->IsDeadSpawn(GetID()))
		return false;

	bool has_save = false;
	MProcList.readlock(__FUNCTION__, __LINE__);
	map<int8, vector<Proc*> >::iterator itr = m_procList.find(PROC_TYPE_DEATH_SAVE);
	if (itr != m_procList.end() && !itr->second.empty())
		has_save = true;
	MProcList.releasereadlock(__FUNCTION__, __LINE__);
	if (!has_save)
		return false;

	in_death_save = true;
	death_save_proc_cast = false;
	// SetHP will not raise a player marked dead, and the hit at 0 hp marked it so
	SetAlive(true);
	SetHP(1);
	// CheckProcs works on a copy of the list: the proc may RemoveProc itself
	CheckProcs(PROC_TYPE_DEATH_SAVE, attacker);
	in_death_save = false;

	if (death_save_proc_cast && GetHP() > 0)
		return true;

	// no proc ran (its chance roll failed): the hit kills after all
	if (GetHP() > 0)
		SetHP(0);
	return false;
}

void Entity::CheckProcs(int8 type, Spawn* target) {
	if (type == 0) {
		LogWrite(COMBAT__ERROR, 0, "Proc", "Entity::CheckProcs called with an invalid type.");
		return;
	}

	vector<Proc*> tmpList;

	MProcList.readlock(__FUNCTION__, __LINE__);
	for (int8 i = 0; i < m_procList[type].size(); i++) {
		// roll per proc, not overall
		float roll = MakeRandomFloat(0, 100);
		Proc* proc = m_procList[type].at(i);
		if (roll <= proc->chance && 
			((!proc->extended_version || proc->health_ratio == 0) || 
			(proc->below_health && !proc->target_health && proc->health_ratio < (int8)GetIntHPRatio()) ||
			(!proc->below_health && !proc->target_health && proc->health_ratio >= (int8)GetIntHPRatio()) ||
			(target && proc->below_health && proc->target_health && proc->health_ratio < (int8)target->GetIntHPRatio()) ||
			(target && !proc->below_health && proc->target_health && proc->health_ratio >= (int8)target->GetIntHPRatio()))
			)
		{
			Proc* tmpProc = new Proc();
			tmpProc->chance = proc->chance;
			tmpProc->item = proc->item;
			tmpProc->spell = proc->spell;
			tmpProc->spellid = proc->spellid;
			tmpProc->damage_type = proc->damage_type;
			tmpProc->health_ratio = proc->health_ratio;
			tmpProc->below_health = proc->below_health;
			tmpProc->target_health = proc->target_health;
			tmpProc->extended_version = proc->extended_version;
			tmpList.push_back(tmpProc);
		}
	}
	MProcList.releasereadlock(__FUNCTION__, __LINE__);


	// Procs can chain (a damage shield hits back, which fires the attacker's own "when hit" proc), and a
	// spell's own script can fire its own proc (Greater Smite gives its target a "when damaged" proc, then
	// damages it). CastProc write-locks the spell's script mutex, which is not recursive: a proc whose spell
	// is already running on this thread (its cast/tick in ProcessSpell, or a proc further up the chain) would
	// deadlock the zone. Skip such procs and cap the chain depth so two entities can never ping-pong procs forever.
	static thread_local int8 proc_chain_depth = 0;

	vector<Proc*>::iterator proc_itr;
	for (proc_itr = tmpList.begin(); proc_itr != tmpList.end();) {
		Proc* tmpProc = *proc_itr;

		bool already_running = SpellScriptLock::RunningOnThisThread(tmpProc->spell);
		if (!already_running && proc_chain_depth < PROC_CHAIN_MAX_DEPTH) {
			proc_chain_depth++;
			CastProc(tmpProc, type, target);
			proc_chain_depth--;
		}
		else {
			LogWrite(COMBAT__DEBUG, 0, "Proc", "Skipped a proc (type %u) on %s: %s", type, GetName(),
					already_running ? "its spell's script is already running on this thread" : "proc chain too deep");
		}

		proc_itr++;
		safe_delete(tmpProc);
	}
}

void Entity::ClearProcs() {
	MProcList.writelock(__FUNCTION__, __LINE__);

	map<int8, vector<Proc*> >::iterator proc_itr;
	vector<Proc*>::iterator itr;
	for (proc_itr = m_procList.begin(); proc_itr != m_procList.end(); proc_itr++) {
		itr = proc_itr->second.begin();
		while (itr != proc_itr->second.end()) {
			safe_delete(*itr);
			itr = proc_itr->second.erase(itr);
		}
		proc_itr->second.clear();
	}
	m_procList.clear();

	MProcList.releasewritelock(__FUNCTION__, __LINE__);
}

sint32 Entity::CalculateHateAmount(Spawn* target, sint32 amt) {
	amt = CalculateFormulaByStat(amt, ITEM_STAT_TAUNT_AMOUNT);

	amt = CalculateFormulaByStat(amt, ITEM_STAT_TAUNT_AND_COMBAT_ART_DAMAGE);

	amt = CalculateFormulaByStat(amt, ITEM_STAT_ABILITY_MODIFIER);
	
	float multiplier = std::max(0.0f, 1.0f + (GetInfoStruct()->get_hate_mod() / 100.0f));
	amt = static_cast<sint32>(amt * multiplier);
	
	return amt;
}

sint32 Entity::CalculateHealAmount(Spawn* target, sint32 amt, int8 crit_mod, bool* crit, bool skip_crit_mod) {
	amt = CalculateFormulaByStat(amt, ITEM_STAT_HEAL_AMOUNT);
	
	amt = CalculateFormulaByStat(amt, ITEM_STAT_SPELL_AND_HEAL);

	//Potency Mod
	amt = (sint32)((float)amt * (1.0f + GetInfoStruct()->get_potency() / 100.0f));
	
	//Ability Mod
	amt += (int32)min((int32)GetInfoStruct()->get_ability_modifier(), (int32)(amt / 2));

	if(!skip_crit_mod){
		if(!crit_mod || crit_mod == 1){
			if(crit_mod == 1) 
				*crit = true;
			else if(!*crit) {
				// Crit Roll
				float chance = (float)max((float)0, (float)GetInfoStruct()->get_crit_chance());
				*crit = (MakeRandomFloat(0, 100) <= chance); 
			}
			if(*crit){
				//Apply total crit multiplier with crit bonus
				amt *= ((GetInfoStruct()->get_crit_bonus() / 100) + 1.3);
			}
		}
	}

	return amt;
}

sint32 Entity::CalculateDamageAmount(Spawn* target, sint32 damage, int8 base_type, int8 damage_type, LuaSpell* spell) {
	bool has_spell = spell && spell->spell;
	return CalculateDamageAmount(target, damage, base_type, damage_type, has_spell ? spell->spell->GetSpellData()->target_type : 0, has_spell ? (sint32)spell->spell->GetSpellData()->spell_book_type : -1);
}

// tooltips: the spell's own target type and spell book type, so a spell scales with INT and a combat art with STR
sint32 Entity::CalculateDamageAmount(Spawn* target, sint32 damage, int8 base_type, int8 damage_type, SpellData* spell_data) {
	return CalculateDamageAmount(target, damage, base_type, damage_type, spell_data ? spell_data->target_type : 0, spell_data ? (sint32)spell_data->spell_book_type : -1);
}

sint32 Entity::CalculateDamageAmount(Spawn* target, sint32 damage, int8 base_type, int8 damage_type, int8 target_type, sint32 spell_book_type) {
	if(damage_type == DAMAGE_PACKET_DAMAGE_TYPE_FOCUS) {
		return damage; // cannot avoid focus damage
	}

	// players: combat arts scale with STR, spells with INT (by ability kind, not damage type);
	// other abilities and spell-less damage go by damage type. No bonus on damage to yourself.
	if(IsPlayer() && target != this) {
		bool uses_str = spell_book_type == SPELL_BOOK_TYPE_COMBAT_ART
			|| (spell_book_type != SPELL_BOOK_TYPE_SPELL && damage_type <= DAMAGE_PACKET_DAMAGE_TYPE_PIERCE);
		float stat_value = uses_str ? info_struct.get_str() : info_struct.get_intel();
		damage = (sint32)((float)damage * (1.0f + GetStatDamageBonus(stat_value)));
	}
	
	// only spells may add spell damage item stat
	if(damage_type >= DAMAGE_PACKET_DAMAGE_TYPE_HEAT && damage_type <= DAMAGE_PACKET_DAMAGE_TYPE_POISON)
	{
		// https://forums.daybreakgames.com/eq2/index.php?threads/potency-and-ability-mod-what.4316/
		// Spell damage model assuming 100% crit chance:
		// (Spell base damage * Base damage modifier * Int bonus * Skill bonus * Potency + Ability modifier) * Crit bonus * Spell double attack
		/** Spell base damage: Get all master spells
			Base damage modifier: Very very rare. Available from Wizard aa Wisdom line(Brainstorm). Get it, cherish it.
			Int bonus: Past 1200 or so int, you will get a 10% increase in spell damage per 30% increase in int. Look at int tooltip to see the numerical value.
			Skill bonus: Past skill cap, 100 points skill is worth 2% increase in minimum spell damage, which translates to 1% overall increase. Looks at the skill that the spell uses, for wizards mostly disruption. Cap is 6.5*level.
			Potency: A straight damage modifier, the more you can get the better. No practical cap.
			Ability modifier: A straight damage modifier. Limited to 50% of the spell base damage, but for a wizard this usually has little consequence. However note that this is not affected by Potency.
			Crit bonus: A straight damage modifier, the more you can get the better. No practical cap. Wizards got 50% intrinsic Crit Bonus that does not show up in the stat window, just add 50 to stat value for calculations.
			Spell double cast: A straight damage modifier, the more you can get the better. You won't be able to get very much of this.
			Makes the spell cast twice with some limitations.
		**/
		// NPCs keep the old INT curve; players get the percent bonus above
		if(!IsPlayer())
			damage = damage + damage * CalculateLevelStatBonus(GetInt()); // lvl 70 * 1200 int = 84000, log10f(84000) = 4.924 / 50.0f = 0.09848
		damage = CalculateFormulaByStat(damage, ITEM_STAT_SPELL_DAMAGE);
	}

	if(base_type == DAMAGE_PACKET_TYPE_SPELL_DAMAGE) {
		damage = CalculateFormulaByStat(damage, ITEM_STAT_SPELL_AND_COMBAT_ART_DAMAGE);
		
		if(target && target->IsEntity() && damage > 0) {
			int16 effective_level_attacker = GetInfoStruct()->get_effective_level() != 0 ? GetInfoStruct()->get_effective_level() : GetLevel();
			float mit_percentage = ((Entity*)target)->CalculateSpellMitigation(damage_type, effective_level_attacker);
			if(mit_percentage > 0.0f) {
				float newDamage = static_cast<float>(damage) * (1.0f - mit_percentage);
				if(newDamage < 0.0f)
					newDamage = 0.0f;
				damage = static_cast<sint32>(std::floor(newDamage));
			}
		}
	}

	// combat abilities only bonus
	if(damage_type <= DAMAGE_PACKET_DAMAGE_TYPE_PIERCE) {
		damage = CalculateFormulaByStat(damage, ITEM_STAT_TAUNT_AND_COMBAT_ART_DAMAGE);
	}

	// Combat Art Damage (703): percent bonus on combat arts only (Brutality, Rousing Cry, Juggernaut)
	if(spell_book_type == SPELL_BOOK_TYPE_COMBAT_ART) {
		damage = CalculateFormulaByStat(damage, ITEM_STAT_COMBAT_ART_DAMAGE);
	}
			
	// Potency mod
	damage = (sint32)((float)damage * (1.0f + GetInfoStruct()->get_potency() / 100.0f));

	int32 modifier = 2;
	if(target_type == SPELL_TARGET_GROUP_AE || target_type == SPELL_TARGET_RAID_AE || target_type == SPELL_TARGET_OTHER_GROUP_AE)
	{
		modifier = 3;
	}

	// Ability mod can only give up to half of damage after potency
	int32 mod = (int32)min(info_struct.get_ability_modifier(), (float)(damage / modifier));
	damage += mod;

	return damage;
}

sint32 Entity::CalculateFormulaByStat(sint32 value, int16 stat) {
	sint32 outValue = value;
	MStats.lock();
	std::map<int16, float>::iterator itr = stats.find(stat);
	if(itr != stats.end())
		outValue = (sint32)((float)value * ((itr->second / 100.0f) + 1.0f));
	MStats.unlock();

	return outValue;
}

int32 Entity::CalculateFormulaByStat(int32 value, int16 stat) {
	int32 outValue = value;
	MStats.lock();
	std::map<int16, float>::iterator itr = stats.find(stat);
	if(itr != stats.end())
		outValue = (int32)((float)value * ((itr->second / 100.0f) + 1.0f));
	MStats.unlock();

	return outValue;
}

int32 Entity::CalculateFormulaBonus(int32 value, float percent_bonus) {
	return (int32)((float)value * ((percent_bonus / 100.0f) + 1.0f));
}

float Entity::CalculateSpellMitigation(int8 damage_type, int16 attacker_level) {
	InfoStruct* info = GetInfoStruct();
	int32 resist = 0;
	switch(damage_type) {
	case DAMAGE_PACKET_DAMAGE_TYPE_SLASH:
	case DAMAGE_PACKET_DAMAGE_TYPE_PIERCE:
	case DAMAGE_PACKET_DAMAGE_TYPE_CRUSH:
		// NPCs (not bots) don't mitigate combat arts: their armor counts against auto-attacks only
		if(IsNPC() && !IsBot())
			return 0.0f;
		return CalculateMitigation(DAMAGE_PACKET_TYPE_SIMPLE_DAMAGE, damage_type, attacker_level);
	case DAMAGE_PACKET_DAMAGE_TYPE_HEAT:
		resist = info->get_heat();
		break;
	case DAMAGE_PACKET_DAMAGE_TYPE_COLD:
		resist = info->get_cold();
		break;
	case DAMAGE_PACKET_DAMAGE_TYPE_MAGIC:
		resist = info->get_magic();
		break;
	case DAMAGE_PACKET_DAMAGE_TYPE_MENTAL:
		resist = info->get_mental();
		break;
	case DAMAGE_PACKET_DAMAGE_TYPE_DIVINE:
		resist = info->get_divine();
		break;
	case DAMAGE_PACKET_DAMAGE_TYPE_DISEASE:
		resist = info->get_disease();
		break;
	case DAMAGE_PACKET_DAMAGE_TYPE_POISON:
		resist = info->get_poison();
		break;
	default:
		return 0.0f;
	}
	return CalculateMitigationPercent(resist, attacker_level, false);
}
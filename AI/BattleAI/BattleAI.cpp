/*
 * BattleAI.cpp, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#include "StdInc.h"
#include "BattleAI.h"
#include "BattleEvaluator.h"
#include "BattleExchangeVariant.h"

#include "StackWithBonuses.h"
#include "EnemyInfo.h"
#include "tbb/parallel_for.h"
#include "../../lib/CStopWatch.h"
#include "../../lib/CThreadHelper.h"
#include "../../lib/battle/CPlayerBattleCallback.h"
#include "../../lib/callback/CBattleCallback.h"
#include "../../lib/callback/IGameInfoCallback.h"
#include "../../lib/mapObjects/CGTownInstance.h"
#include "../../lib/spells/CSpellHandler.h"
#include "../../lib/spells/ISpellMechanics.h"
#include "../../lib/battle/BattleAction.h"
#include "../../lib/battle/BattleStateInfoForRetreat.h"
#include "../../lib/battle/CObstacleInstance.h"
#include "../../lib/bonuses/BonusCustomTypes.h"
#include "../../lib/networkPacks/PacksForClientBattle.h"
#include "../../lib/StartInfo.h"
#include "../../lib/CStack.h" // TODO: remove
                              // Eventually only IBattleInfoCallback and battle::Unit should be used,
                              // CUnitState should be private and CStack should be removed completely
#include "../../lib/logging/VisualLogger.h"

#include <cstdlib>
#include <fstream>
#include <mutex>
#include <sstream>

#define LOGL(text) print(text)
#define LOGFL(text, formattingEl) print(boost::str(boost::format(text) % formattingEl))

namespace
{
const char * rolloutPath()
{
	const char * path = std::getenv("VCMI_BATTLEAI_ROLLOUT_PATH");
	return path && path[0] ? path : nullptr;
}

bool rolloutSpellsDisabled()
{
	const char * value = std::getenv("VCMI_BATTLEAI_DISABLE_SPELLS");
	return value && value[0] == '1' && value[1] == '\0';
}

std::string jsonEscape(const std::string & text)
{
	std::string result;
	result.reserve(text.size() + 16);
	for(char ch : text)
	{
		switch(ch)
		{
		case '\\': result += "\\\\"; break;
		case '"': result += "\\\""; break;
		case '\n': result += "\\n"; break;
		case '\r': result += "\\r"; break;
		case '\t': result += "\\t"; break;
		default: result += ch; break;
		}
	}
	return result;
}

std::string rolloutBattleId(const BattleID & battleID)
{
	const auto nativeId = std::to_string(battleID.getNum());
	const char * runId = std::getenv("VCMI_BATTLEAI_ROLLOUT_RUN_ID");
	if(!runId || !runId[0])
		return nativeId;
	return std::string(runId) + "-" + nativeId;
}

void appendRolloutRecord(const std::string & record)
{
	const char * path = rolloutPath();
	if(!path)
		return;

	static std::mutex mutex;
	static std::ofstream output;
	std::lock_guard<std::mutex> guard(mutex);
	if(!output.is_open())
		output.open(path, std::ios::out | std::ios::app);
	if(!output)
	{
		logGlobal->error("Cannot open BattleAI rollout file: %s", path);
		return;
	}
	output << record << '\n';
	output.flush();
}

int rolloutWarMachineKind(const CStack * stack)
{
	const auto creature = stack->unitType()->getId();
	if(creature == CreatureID::BALLISTA) return 1;
	if(creature == CreatureID::FIRST_AID_TENT) return 2;
	if(creature == CreatureID::CATAPULT) return 4;
	if(creature == CreatureID::AMMO_CART) return 3;
	if(creature == CreatureID::ARROW_TOWERS) return 5;
	if(stack->hasBonusOfType(BonusType::SIEGE_WEAPON)) return 3;
	return 0;
}

int rolloutMeleeDamageBoost(const CStack * stack)
{
	return stack->valOfBonuses(Selector::typeSubtype(
		BonusType::PERCENTAGE_DAMAGE_BOOST, BonusCustomSubtype::damageTypeMelee));
}

int rolloutRangedDamageBoost(const CStack * stack)
{
	return stack->valOfBonuses(Selector::typeSubtype(
		BonusType::PERCENTAGE_DAMAGE_BOOST, BonusCustomSubtype::damageTypeRanged));
}

int rolloutDamageReduction(const CStack * stack)
{
	static const auto selector = Selector::typeSubtype(
		BonusType::GENERAL_DAMAGE_REDUCTION, BonusCustomSubtype::damageTypeAll)
		.And(Selector::sourceTypeSel(BonusSource::SPELL_EFFECT).Not());
	return stack->valOfBonuses(selector);
}

int rolloutSiegeHeroAttack(const CStack * stack)
{
	if(!stack->hasBonusOfType(BonusType::SIEGE_WEAPON) || stack->creatureIndex() == CreatureID::ARROW_TOWERS)
		return 0;
	static const auto selector = Selector::sourceTypeSel(BonusSource::ARTIFACT)
		.Or(Selector::sourceTypeSel(BonusSource::HERO_BASE_SKILL))
		.And(Selector::typeSubtype(BonusType::PRIMARY_SKILL, BonusSubtypeID(PrimarySkill::ATTACK)));
	return stack->valOfBonuses(selector);
}

int rolloutTurnStatus(const CStack * stack)
{
	if(stack->defending) return 3;
	if(stack->waiting) return 1;
	if(stack->movedThisRound) return 2;
	return 0;
}

std::string rolloutState(const BattleID & battleID, const CStack * activeStack,
	const std::shared_ptr<CBattleCallback> & cb)
{
	auto battle = cb->getBattle(battleID);
	std::ostringstream req;
	req << "ROUND " << battle->battleGetRound() << "\n";
	req << "ACTIVE " << activeStack->unitId() << "\n";

	if(const auto * town = battle->battleGetDefendedTown())
	{
		static const EWallPart wallParts[] = {
			EWallPart::KEEP, EWallPart::BOTTOM_TOWER, EWallPart::BOTTOM_WALL,
			EWallPart::BELOW_GATE, EWallPart::OVER_GATE, EWallPart::UPPER_WALL,
			EWallPart::UPPER_TOWER, EWallPart::GATE,
		};
		req << "TOWN " << town->getTownLevel() << "\n";
		for(EWallPart part : wallParts)
			req << "WALL " << static_cast<int>(part) << " "
				<< static_cast<int>(battle->battleGetWallState(part)) << "\n";
		req << "GATE " << static_cast<int>(battle->battleGetGateState()) << "\n";
		for(const auto & obstacle : battle->battleGetAllObstacles())
			if(obstacle->obstacleType == CObstacleInstance::MOAT)
				for(const BattleHex & hex : obstacle->getAffectedTiles())
					req << "MOAT " << hex.toInt() << "\n";
	}

	for(const CStack * stack : battle->battleGetAllStacks(true))
	{
		req << "STACK "
			<< stack->unitId() << " "
			<< static_cast<int>(stack->unitSide()) << " "
			<< static_cast<int>(stack->unitType()->getId()) << " "
			<< stack->getCount() << " "
			<< stack->getFirstHPleft() << " "
			<< stack->getPosition().toInt() << " "
			<< stack->shots.available() << " "
			<< (stack->doubleWide() ? 1 : 0) << " "
			<< rolloutTurnStatus(stack) << " "
			<< rolloutWarMachineKind(stack) << " "
			<< stack->getAttack(false) << " "
			<< stack->getDefense(false) << " "
			<< stack->getInitiative(0) << " "
			<< stack->counterAttacks.available() << " "
			<< stack->moraleVal() << " "
			<< stack->luckVal() << " "
			<< rolloutMeleeDamageBoost(stack) << " "
			<< rolloutRangedDamageBoost(stack) << " "
			<< rolloutDamageReduction(stack) << " "
			<< rolloutSiegeHeroAttack(stack) << "\n";
	}

	std::vector<battle::Units> turns;
	battle->battleGetTurnOrder(turns, 0, 1);
	if(!turns.empty())
		for(const auto * unit : turns.front())
			if(unit != nullptr)
				req << "ORDER " << unit->unitId() << "\n";

	for(const auto & obstacle : battle->battleGetAllObstacles())
	{
		if(!obstacle->blocksTiles())
			continue;
		for(const BattleHex & hex : obstacle->getAffectedTiles())
			req << "OBSTACLE " << hex.toInt() << "\n";
	}
	req << "END\n";
	return req.str();
}

void recordDecision(const BattleID & battleID, const CStack * stack,
	const std::string & state, const BattleAction & action)
{
	if(!rolloutPath())
		return;
	std::ostringstream record;
	record << "{\"kind\":\"decision\",\"battle_id\":\"" << jsonEscape(rolloutBattleId(battleID)) << "\""
		<< ",\"actor_side\":" << static_cast<int>(stack->unitSide())
		<< ",\"state\":\"" << jsonEscape(state) << "\",\"native_action_type\":"
		<< static_cast<int>(action.actionType) << ",\"native_action_stack\":" << action.stackNumber
		<< ",\"native_action_targets\":[";
	for(size_t i = 0; i < action.target.size(); ++i)
	{
		if(i) record << ',';
		const auto & target = action.target[i];
		record << "{\"unit\":" << target.unitValue << ",\"hex\":" << target.hexValue.toInt() << '}';
	}
	record << "]}";
	appendRolloutRecord(record.str());
}

void recordBattleResult(const BattleID & battleID, const BattleResult * result)
{
	if(!rolloutPath() || !result)
		return;
	std::ostringstream record;
	record << "{\"kind\":\"result\",\"battle_id\":\"" << jsonEscape(rolloutBattleId(battleID)) << "\""
		<< ",\"result\":" << static_cast<int>(result->result)
		<< ",\"winner\":" << static_cast<int>(result->winner) << '}';
	appendRolloutRecord(record.str());
}

void recordMatchResult(const BattleID & battleID, BattleSide nativeSide, const BattleResult * result)
{
	const char * path = std::getenv("VCMI_BATTLEAI_MATCH_RESULT_PATH");
	if(!path || !path[0] || !result)
		return;

	const char * rawMatchId = std::getenv("VCMI_BATTLEAI_MATCH_ID");
	const std::string matchId = jsonEscape(rawMatchId ? rawMatchId : "unknown");
	std::ofstream output(path, std::ios::out | std::ios::app);
	if(!output)
	{
		logGlobal->error("Cannot open BattleAI match result file: %s", path);
		return;
	}
	output << "{\"kind\":\"battle_result\",\"match_id\":\"" << matchId
		<< "\",\"battle_id\":" << battleID.getNum()
		<< ",\"native_battle_ai_side\":" << static_cast<int>(nativeSide)
		<< ",\"result\":" << static_cast<int>(result->result)
		<< ",\"winner\":" << static_cast<int>(result->winner) << '}' << '\n';
	output.flush();
}
}

CBattleAI::CBattleAI()
	: side(BattleSide::NONE),
	wasWaitingForRealize(false)
{
}

CBattleAI::~CBattleAI()
{
	if(cb)
	{
		//Restore previous state of CB - it may be shared with the main AI (like VCAI)
		cb->waitTillRealize = wasWaitingForRealize;
	}
}

void logHexNumbers()
{
#if BATTLE_TRACE_LEVEL >= 1
	logVisual->updateWithLock("hexes", [](IVisualLogBuilder & b)
		{
			for(BattleHex hex = BattleHex(0); hex < GameConstants::BFIELD_SIZE; ++hex)
				b.addText(hex, std::to_string(hex.toInt()));
		});
#endif
}

void CBattleAI::initBattleInterface(std::shared_ptr<Environment> ENV, std::shared_ptr<CBattleCallback> CB)
{
	env = ENV;
	cb = CB;
	playerID = *CB->getPlayerID();
	wasWaitingForRealize = CB->waitTillRealize;
	CB->waitTillRealize = false;
	movesSkippedByDefense = 0;

	logHexNumbers();
}

void CBattleAI::initBattleInterface(std::shared_ptr<Environment> ENV, std::shared_ptr<CBattleCallback> CB, AutocombatPreferences autocombatPreferences)
{
	initBattleInterface(ENV, CB);
	autobattlePreferences = autocombatPreferences;
}

BattleAction CBattleAI::useHealingTent(const BattleID & battleID, const CStack *stack)
{
	auto healingTargets = cb->getBattle(battleID)->battleGetStacks(CBattleInfoEssentials::ONLY_MINE);
	std::map<int, const CStack*> woundHpToStack;
	for(const auto * stack : healingTargets)
	{
		if(auto woundHp = stack->getMaxHealth() - stack->getFirstHPleft())
			woundHpToStack[woundHp] = stack;
	}

	if(woundHpToStack.empty())
		return BattleAction::makeDefend(stack);
	else
		return BattleAction::makeHeal(stack, woundHpToStack.rbegin()->second); //last element of the woundHpToStack is the most wounded stack
}

void CBattleAI::yourTacticPhase(const BattleID & battleID, int distance)
{
	cb->battleMakeTacticAction(battleID, BattleAction::makeEndOFTacticPhase(cb->getBattle(battleID)->battleGetTacticsSide()));
}

static float getStrengthRatio(std::shared_ptr<CBattleInfoCallback> cb, BattleSide side)
{
	auto stacks = cb->battleGetAllStacks();
	auto our = 0;
	auto enemy = 0;

	for(auto stack : stacks)
	{
		auto creature = stack->creatureId().toCreature();

		if(!creature)
			continue;

		if(stack->unitSide() == side)
			our += stack->getCount() * creature->getAIValue();
		else
			enemy += stack->getCount() * creature->getAIValue();
	}

	return enemy == 0 ? 1.0f : static_cast<float>(our) / enemy;
}

int getSimulationTurnsCount(const StartInfo * startInfo)
{
	return startInfo->difficulty < 4 ? 2 : 10;
}

void CBattleAI::activeStack(const BattleID & battleID, const CStack * stack )
{
	LOG_TRACE_PARAMS(logAi, "stack: %s", stack->nodeName());
	const std::string stateAtDecision = rolloutPath() ? rolloutState(battleID, stack, cb) : std::string{};
	auto submitAction = [&](const BattleAction & action)
	{
		recordDecision(battleID, stack, stateAtDecision, action);
		cb->battleMakeUnitAction(battleID, action);
	};

	auto timeElapsed = [](std::chrono::time_point<std::chrono::high_resolution_clock> start) -> uint64_t
	{
		auto end = std::chrono::high_resolution_clock::now();

		return std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
	};

	BattleAction result = BattleAction::makeDefend(stack);

	auto start = std::chrono::high_resolution_clock::now();

	if(stack->creatureId() == CreatureID::CATAPULT)
	{
		submitAction(useCatapult(battleID, stack));
		return;
	}
	if(stack->hasBonusOfType(BonusType::SIEGE_WEAPON) && stack->hasBonusOfType(BonusType::HEALER))
	{
		submitAction(useHealingTent(battleID, stack));
		return;
	}

#if BATTLE_TRACE_LEVEL>=1
	logAi->trace("Build evaluator and targets");
#endif

	BattleEvaluator evaluator(
		env, cb, stack, playerID, battleID, side,
		getStrengthRatio(cb->getBattle(battleID), side),
		getSimulationTurnsCount(env->game()->getStartInfo()));

	result = evaluator.selectStackAction(stack);

	if(autobattlePreferences.enableSpellsUsage && !rolloutSpellsDisabled() && evaluator.canCastSpell())
	{
		auto spelCasted = evaluator.attemptCastingSpell(stack);

		if(spelCasted)
		{
			// Hero spells are outside the JAX 195-action interface. Keep the
			// decision in the raw log so conversion can reject this battle.
			BattleAction unsupported;
			unsupported.side = stack->unitSide();
			unsupported.stackNumber = stack->unitId();
			unsupported.actionType = EActionType::HERO_SPELL;
			recordDecision(battleID, stack, stateAtDecision, unsupported);
			return;
		}
	}

	logAi->trace("Spellcast attempt completed in %lld", timeElapsed(start));

	if(auto action = considerFleeingOrSurrendering(battleID))
	{
		submitAction(*action);
		return;
	}

	if(result.actionType == EActionType::DEFEND)
	{
		movesSkippedByDefense++;
	}
	else if(result.actionType != EActionType::WAIT)
	{
		movesSkippedByDefense = 0;
	}

	logAi->trace("BattleAI decision made in %lld", timeElapsed(start));

	submitAction(result);
}

BattleAction CBattleAI::useCatapult(const BattleID & battleID, const CStack * stack)
{
	BattleAction attack;
	BattleHex targetHex = BattleHex::INVALID;

	if(cb->getBattle(battleID)->battleGetGateState() == EGateState::CLOSED)
	{
		targetHex = cb->getBattle(battleID)->wallPartToBattleHex(EWallPart::GATE);
	}
	else
	{
		std::array wallParts {
			EWallPart::KEEP,
			EWallPart::BOTTOM_TOWER,
			EWallPart::UPPER_TOWER,
			EWallPart::BELOW_GATE,
			EWallPart::OVER_GATE,
			EWallPart::BOTTOM_WALL,
			EWallPart::UPPER_WALL
		};

		for(auto wallPart : wallParts)
		{
			auto wallState = cb->getBattle(battleID)->battleGetWallState(wallPart);

			if(wallState != EWallState::NONE && wallState != EWallState::DESTROYED)
			{
				targetHex = cb->getBattle(battleID)->wallPartToBattleHex(wallPart);
				break;
			}
		}
	}

	if(!targetHex.isValid())
	{
		return BattleAction::makeDefend(stack);
	}

	attack.aimToHex(targetHex);
	attack.actionType = EActionType::CATAPULT;
	attack.side = side;
	attack.stackNumber = stack->unitId();

	movesSkippedByDefense = 0;

	return attack;
}

void CBattleAI::battleStart(const BattleID & battleID, const CCreatureSet *army1, const CCreatureSet *army2, int3 tile, const CGHeroInstance *hero1, const CGHeroInstance *hero2, BattleSide Side, bool replayAllowed)
{
	LOG_TRACE(logAi);
	side = Side;
}

void CBattleAI::battleEnd(const BattleID & battleID, const BattleResult * result, QueryID queryID)
{
	(void)queryID;
	if(side == BattleSide::ATTACKER)
		recordBattleResult(battleID, result);
	recordMatchResult(battleID, side, result);
}

void CBattleAI::print(const std::string &text) const
{
	logAi->trace("%s Battle AI[%p]: %s", playerID.toString(), this, text);
}

std::optional<BattleAction> CBattleAI::considerFleeingOrSurrendering(const BattleID & battleID)
{
	BattleStateInfoForRetreat bs;

	bs.canFlee = cb->getBattle(battleID)->battleCanFlee();
	bs.canSurrender = cb->getBattle(battleID)->battleCanSurrender(playerID);
	bs.ourSide = cb->getBattle(battleID)->battleGetMySide();
	bs.ourHero = cb->getBattle(battleID)->battleGetMyHero();
	bs.enemyHero = nullptr;

	for(auto stack : cb->getBattle(battleID)->battleGetAllStacks(false))
	{
		if(stack->alive())
		{
			if(stack->unitSide() == bs.ourSide)
				bs.ourStacks.push_back(stack);
			else
			{
				bs.enemyStacks.push_back(stack);
				bs.enemyHero = cb->getBattle(battleID)->battleGetOwnerHero(stack);
			}
		}
	}

	bs.turnsSkippedByDefense = movesSkippedByDefense / bs.ourStacks.size();

	if(!bs.canFlee && !bs.canSurrender)
	{
		return std::nullopt;
	}

	auto result = cb->makeSurrenderRetreatDecision(battleID, bs);

	if(!result && bs.canFlee && bs.turnsSkippedByDefense > 30)
	{
		return BattleAction::makeRetreat(bs.ourSide);
	}

	return result;
}




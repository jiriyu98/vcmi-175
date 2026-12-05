/*
 * JaxAI.cpp, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 * Built against VCMI 1.7.5 (commit 6901839). Differences from the master-branch
 * build of this plugin are marked "1.7.5:" and are limited to the API surface:
 * 1.7.5 has no ``CUnitState::getTurnStatus()`` and no ``isBallista()`` /
 * ``isFirstAidTent()`` / ``isCatapult()`` helpers, and war machines are matched
 * by ``CreatureID``.
 */
#include "StdInc.h"
#include "JaxAI.h"

#include "../../lib/CStack.h"
#include "../../lib/CCreatureHandler.h"
#include "../../lib/battle/BattleInfo.h"
#include "../../lib/battle/CObstacleInstance.h"
#include "../../lib/battle/CPlayerBattleCallback.h"
#include "../../lib/bonuses/Bonus.h"
#include "../../lib/bonuses/BonusCustomTypes.h"
#include "../../lib/callback/CBattleCallback.h"
#include "../../lib/constants/EntityIdentifiers.h"
#include "../../lib/logging/CLogger.h"
#include "../../lib/mapObjects/CGTownInstance.h"

#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <sstream>
#include <string>

#ifndef _WIN32
#  include <arpa/inet.h>
#  include <csignal>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace
{
constexpr int DEFAULT_PORT = 7777;
// Seconds to wait for the policy server. 0 = wait forever, which the server's
// interactive gate (--gate) needs: a human may take longer than 30 s and a
// timeout silently degrades the action to DEFEND. Override with
// VCMI_JAX_AI_TIMEOUT.
constexpr int DEFAULT_TIMEOUT_SECONDS = 30;

std::string envOr(const char * name, const std::string & fallback)
{
	const char * value = std::getenv(name);
	return value ? std::string(value) : fallback;
}

/// 1.7.5: the same four states as master's ``UnitTurnStatus`` (READY=0,
/// WAITING=1, ACTED=2, DEFENDED=3), derived from the public per-turn flags.
int turnStatusOf(const CStack * stack)
{
	if(stack->defending)
		return 3; // DEFENDED
	if(stack->waiting)
		return 1; // WAITING
	if(stack->movedThisRound)
		return 2; // ACTED
	return 0;     // READY
}

/// 1.7.5: war machines are identified by creature id, not by isBallista() etc.
int meleeDamageBoost(const CStack * stack)
{
	return stack->valOfBonuses(
		Selector::typeSubtype(BonusType::PERCENTAGE_DAMAGE_BOOST, BonusCustomSubtype::damageTypeMelee)
	);
}

int rangedDamageBoost(const CStack * stack)
{
	return stack->valOfBonuses(
		Selector::typeSubtype(BonusType::PERCENTAGE_DAMAGE_BOOST, BonusCustomSubtype::damageTypeRanged)
	);
}

int damageReduction(const CStack * stack)
{
	// Armorer: GENERAL_DAMAGE_REDUCTION damageTypeAll from hero skills/artifacts,
	// excluding spell effects (Magic Shield etc. are spell-based and not modelled).
	static const auto selector = Selector::typeSubtype(
		BonusType::GENERAL_DAMAGE_REDUCTION, BonusCustomSubtype::damageTypeAll
	).And(Selector::sourceTypeSel(BonusSource::SPELL_EFFECT).Not());
	return stack->valOfBonuses(selector);
}

int siegeHeroAttack(const CStack * stack)
{
	if(!stack->hasBonusOfType(BonusType::SIEGE_WEAPON) || stack->creatureIndex() == CreatureID::ARROW_TOWERS)
		return 0;
	// The ballista's per-creature damage is multiplied by (hero attack + 1),
	// where the hero attack is the artifact + hero base-skill attack sum
	// (DamageCalculator::getBaseDamageBlessCurse).
	static const auto selector = Selector::sourceTypeSel(BonusSource::ARTIFACT)
		.Or(Selector::sourceTypeSel(BonusSource::HERO_BASE_SKILL))
		.And(Selector::typeSubtype(BonusType::PRIMARY_SKILL, BonusSubtypeID(PrimarySkill::ATTACK)));
	return stack->valOfBonuses(selector);
}

int warMachineKind(const CStack * stack)
{
	const auto creature = stack->unitType()->getId();
	if(creature == CreatureID::BALLISTA)
		return 1;
	if(creature == CreatureID::FIRST_AID_TENT)
		return 2;
	if(creature == CreatureID::CATAPULT)
		return 4;
	if(creature == CreatureID::AMMO_CART)
		return 3;
	if(creature == CreatureID::ARROW_TOWERS)
		return 5; // arrow tower (off the board; server maps it by position)
	if(stack->hasBonusOfType(BonusType::SIEGE_WEAPON))
		return 3; // any other siege weapon
	return 0;
}
}

CJaxAI::CJaxAI()
{
#ifndef _WIN32
	std::signal(SIGPIPE, SIG_IGN);
#endif
	logGlobal->info("JaxAI: created");
}

CJaxAI::~CJaxAI()
{
	closeServer();
	logGlobal->info("JaxAI: destroyed");
}

void CJaxAI::closeServer()
{
#ifndef _WIN32
	if(sock >= 0)
	{
		::close(sock);
		sock = -1;
	}
#endif
}

bool CJaxAI::connectToServer()
{
#ifdef _WIN32
	return false;
#else
	const std::string host = envOr("VCMI_JAX_AI_HOST", "127.0.0.1");
	const int port = std::atoi(envOr("VCMI_JAX_AI_PORT", std::to_string(DEFAULT_PORT)).c_str());

	int fd = ::socket(AF_INET, SOCK_STREAM, 0);
	if(fd < 0)
		return false;

	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(static_cast<uint16_t>(port));
	if(::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1)
	{
		::close(fd);
		return false;
	}

	timeval tv{};
	tv.tv_sec = std::atoi(
		envOr("VCMI_JAX_AI_TIMEOUT", std::to_string(DEFAULT_TIMEOUT_SECONDS)).c_str());
	if(tv.tv_sec > 0)
	{
		::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	}

	if(::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
	{
		::close(fd);
		return false;
	}

	sock = fd;
	logGlobal->info("JaxAI: connected to %s:%d", host, port);
	return true;
#endif
}

std::string CJaxAI::exchange(const std::string & request)
{
#ifdef _WIN32
	(void)request;
	return "";
#else
	if(sock < 0 && !connectToServer())
		return "";

	size_t sent = 0;
	while(sent < request.size())
	{
		ssize_t n = ::send(sock, request.data() + sent, request.size() - sent, 0);
		if(n <= 0)
		{
			closeServer();
			return "";
		}
		sent += static_cast<size_t>(n);
	}

	std::string reply;
	char buffer[512];
	while(true)
	{
		ssize_t n = ::recv(sock, buffer, sizeof(buffer), 0);
		if(n <= 0)
		{
			closeServer();
			return "";
		}
		reply.append(buffer, static_cast<size_t>(n));
		if(reply.find('\n') != std::string::npos)
			break;
	}
	return reply.substr(0, reply.find('\n'));
#endif
}

void CJaxAI::initBattleInterface(std::shared_ptr<Environment> ENV, std::shared_ptr<CBattleCallback> CB)
{
	(void)ENV;
	cb = CB;
}

void CJaxAI::initBattleInterface(
	std::shared_ptr<Environment> ENV,
	std::shared_ptr<CBattleCallback> CB,
	AutocombatPreferences autocombatPreferences)
{
	(void)autocombatPreferences;
	initBattleInterface(ENV, CB);
}

void CJaxAI::yourTacticPhase(const BattleID & battleID, int distance)
{
	(void)distance;
	cb->battleMakeTacticAction(
		battleID,
		BattleAction::makeEndOFTacticPhase(cb->getBattle(battleID)->battleGetTacticsSide()));
}

void CJaxAI::activeStack(const BattleID & battleID, const CStack * stack)
{
	if(!cb)
		return;

	auto battle = cb->getBattle(battleID);
	std::ostringstream req;
	req << "ROUND " << battle->battleGetRound() << "\n";
	req << "ACTIVE " << stack->unitId() << "\n";

	// Siege state: wall hp per part, the drawbridge and the town level (which
	// scales the arrow-tower damage), plus the moat tiles.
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

	for(const CStack * s : battle->battleGetAllStacks(true))
	{
		req << "STACK "
			<< s->unitId() << " "
			<< static_cast<int>(s->unitSide()) << " "
			<< static_cast<int>(s->unitType()->getId()) << " "
			<< s->getCount() << " "
			<< s->getFirstHPleft() << " "
			<< s->getPosition().toInt() << " "
			<< s->shots.available() << " "
			<< (s->doubleWide() ? 1 : 0) << " "
			<< turnStatusOf(s) << " "
			<< warMachineKind(s) << " "
			<< s->getAttack(false) << " "
			<< s->getDefense(false) << " "
			<< s->getInitiative(0) << " "
			<< s->counterAttacks.available() << " "
			<< s->moraleVal() << " "
			<< s->luckVal() << " "
			<< meleeDamageBoost(s) << " "
			<< rangedDamageBoost(s) << " "
			<< damageReduction(s) << " "
			<< siegeHeroAttack(s) << "\n";
	}

	// The exact VCMI turn order for the current round (the active stack first).
	// Our server can project the same rule, but sending it removes any doubt.
	std::vector<battle::Units> turns;
	battle->battleGetTurnOrder(turns, 0, 1);
	if(!turns.empty())
		for(const auto * unit : turns.front())
			if(unit != nullptr)
				req << "ORDER " << unit->unitId() << "\n";

	// Movement-blocking obstacle hexes, so the policy sees the same board VCMI
	// does.
	for(const auto & obstacle : battle->battleGetAllObstacles())
	{
		if(!obstacle->blocksTiles())
			continue;
		for(const BattleHex & hex : obstacle->getAffectedTiles())
			req << "OBSTACLE " << hex.toInt() << "\n";
	}

	req << "END\n";

	const std::string reply = exchange(req.str());
	BattleAction action = BattleAction::makeDefend(stack);

	if(!reply.empty())
	{
		std::istringstream in(reply);
		std::string type;
		in >> type;

		if(type == "move")
		{
			int hex = -1;
			in >> hex;
			if(hex >= 0)
				action = BattleAction::makeMove(stack, BattleHex(hex));
		}
		else if(type == "melee")
		{
			int uid = -1;
			int hex = -1;
			in >> uid >> hex;
			const CStack * target = battle->battleGetStackByID(uid, false);
			if(target != nullptr && hex >= 0)
				action = BattleAction::makeMeleeAttack(stack, target, BattleHex(hex));
		}
		else if(type == "shoot")
		{
			int uid = -1;
			in >> uid;
			const CStack * target = battle->battleGetStackByID(uid, false);
			if(target != nullptr)
				action = BattleAction::makeShotAttack(stack, target);
		}
		else if(type == "wait")
		{
			action = BattleAction::makeWait(stack);
		}
	}

	logGlobal->info("JaxAI: %s -> %s", stack->nodeName(), reply.empty() ? "defend (no server)" : reply);
	cb->battleMakeUnitAction(battleID, action);
}

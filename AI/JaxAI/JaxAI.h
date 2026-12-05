/*
 * JaxAI.h, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#pragma once

#include "../../lib/callback/CBattleGameInterface.h"
#include "../../lib/battle/AutocombatPreferences.h"
#include "../../lib/battle/BattleAction.h"

class CBattleCallback;
class CStack;

/// Battle AI that forwards every `activeStack` decision to a local Python policy
/// server (vcmi-jax-gym) over TCP and applies the returned action. The Python
/// side owns the policy and optional MCTS; this class only translates the
/// battle state and the action.
///
/// Built for VCMI release 1.7.5 (commit 6901839). In 1.7.5 battle AIs are
/// dynamically loaded shared libraries: this class is instantiated by
/// ``GetNewBattleAI`` in ``main.cpp`` and selected with the VCMI settings
/// ``ai.combatEnemyAI`` / ``combatAlliedAI`` / ``combatNeutralAI``, or by the
/// ``JaxAdventureAI`` adventure plugin for a computer player's battles.
///
/// This is a battle-only interface; Nullkiller2 selects it for one player while
/// the other player's battle interface remains native BattleAI.
class CJaxAI : public CBattleGameInterface
{
	std::shared_ptr<CBattleCallback> cb;
	int sock = -1;

	bool connectToServer();
	std::string exchange(const std::string & request);
	void closeServer();

public:
	CJaxAI();
	~CJaxAI() override;

	void initBattleInterface(
		std::shared_ptr<Environment> ENV,
		std::shared_ptr<CBattleCallback> CB) override;
	void initBattleInterface(
		std::shared_ptr<Environment> ENV,
		std::shared_ptr<CBattleCallback> CB,
		AutocombatPreferences autocombatPreferences) override;

	void activeStack(const BattleID & battleID, const CStack * stack) override;
	void yourTacticPhase(const BattleID & battleID, int distance) override;
};

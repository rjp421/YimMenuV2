#pragma once
#include "game/gta/Player.hpp"

#include <cstdint>

namespace rage
{
	class netSyncTree;
	class netObject;
}

namespace YimMenu
{
	// Checks the data of incoming clone creates and syncs before the game applies it (port of legacy YimMenu's can_apply_data checks)
	class SyncProtections
	{
	public:
		// Set by the clone create/sync hooks and for packed events (GIVE_CONTROL's migration data) while the game handles the
		// message, so the checks know who sent the data.
		// CanApplyData is also called for things that don't come from the network; those are not checked.
		class SenderScope
		{
		public:
			SenderScope(Player sender);
			~SenderScope();

		private:
			Player m_Previous;
		};

		// returns true if the game must not apply the data
		static bool ShouldReject(rage::netSyncTree* tree, rage::netObject* object);

		// the sender of the clone create/sync being handled on this thread (empty outside of one)
		static Player GetCurrentSender();

		// remembers who sent the last clone create or sync we accepted for an object (its owner as we last saw it); empty clears it
		static void SetLastOwner(std::uint16_t object_id, Player owner);

		// true if the sender owned the object before us. When we take control of someone's vehicle (getting in, towing it,
		// requesting control), their game keeps syncing it for a while, which isn't an attack
		static bool IsPreviousOwner(Player sender, std::uint16_t object_id);
	};
}

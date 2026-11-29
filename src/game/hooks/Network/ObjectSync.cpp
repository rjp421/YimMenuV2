#include "core/commands/BoolCommand.hpp"
#include "core/hooking/DetourHook.hpp"
#include "game/backend/Detections.hpp"
#include "game/backend/NetRecorder.hpp"
#include "game/backend/Players.hpp"
#include "game/backend/Self.hpp"
#include "game/backend/SyncProtections.hpp"
#include "game/gta/Natives.hpp"
#include "game/hooks/Hooks.hpp"
#include "game/pointers/Pointers.hpp"
#include "types/network/netObject.hpp"

#include <array>
#include <chrono>
#include <deque>

namespace YimMenu::Hooks
{
	using BlockReason = NetRecorder::BlockReason;

	static constexpr std::uint16_t MAX_OBJECT_TYPE = static_cast<std::uint16_t>(rage::netObject::Type::MAX);

	static BoolCommand _BlockPedSpam{"blockpedspam", "Block Ped Spam", "Refuses peds from a player who sends more than 500 ped creates within 60 seconds. A flood of peds closes the game", true};

	// Menus crash players by flooding peds, re-creating the same ones over and over. Counted over a minute and
	// with repeats included, because in 10 seconds a flood looks like a normal player bringing many ambient peds into
	// range; over a minute normal players stay near 300 and a flood is far above
	static constexpr std::size_t PED_SPAM_LIMIT = 500;
	static constexpr auto PED_SPAM_WINDOW = std::chrono::seconds(60);
	// a refused create is sent again, so this lasts while the flood goes on
	static constexpr auto PED_SPAM_COOLDOWN = std::chrono::seconds(30);

	// runs on the network thread only, like the other clone handlers
	static bool IsPedSpam(Player sender, std::uint16_t object_type, std::uint16_t object_id)
	{
		if (object_type != static_cast<std::uint16_t>(rage::netObject::Type::PED) || !sender || sender.GetId() < 0 || sender.GetId() >= 32 || !_BlockPedSpam.GetState() || NETWORK::NETWORK_IS_ACTIVITY_SESSION())
			return false;

		struct SpamState
		{
			std::uint64_t m_Rid{}; // a slot can be reused by another player within the window
			std::deque<std::chrono::steady_clock::time_point> m_Creates;
			std::chrono::steady_clock::time_point m_RefuseUntil{};
			std::chrono::steady_clock::time_point m_LastLog{};
		};
		static std::array<SpamState, 32> states;
		auto& state = states[sender.GetId()];
		if (auto rid = sender.GetRID(); state.m_Rid != rid)
			state = SpamState{rid};

		auto now = std::chrono::steady_clock::now();
		while (!state.m_Creates.empty() && now - state.m_Creates.front() > PED_SPAM_WINDOW)
			state.m_Creates.pop_front();
		state.m_Creates.push_back(now);
		if (state.m_Creates.size() > PED_SPAM_LIMIT)
			state.m_RefuseUntil = now + PED_SPAM_COOLDOWN;

		if (now >= state.m_RefuseUntil)
			return false;

		NetRecorder::Record(sender, NetRecorder::Kind::Blocked, object_id, static_cast<std::uint32_t>(BlockReason::PedSpam));
		// log and count it at most once per 10 seconds per sender
		if (now - state.m_LastLog > std::chrono::seconds(10))
		{
			state.m_LastLog = now;
			LOGF(WARNING, "Blocked ped spam from {}: {} ped creates in 60 seconds (object {})", sender.GetName(), state.m_Creates.size(), object_id);
			NetRecorder::DumpBlocked("ped spam", sender, "peds", true);
			Detections::Add(sender, DetectionLevel::Strong, "spawning peds");
		}
		return true;
	}

	static const char* GetSenderName(Player player)
	{
		return player ? player.GetName() : "unknown";
	}

	// nobody else can legitimately create, sync or delete our own ped, or a vehicle that we control
	static bool TargetsOurEntity(std::uint16_t object_id, BlockReason& reason)
	{
		if (Self::GetPed().GetPointer<void*>() && Self::GetPed().GetNetworkObjectId() == object_id)
		{
			reason = BlockReason::OwnPed;
			return true;
		}

		if (Self::GetVehicle() && Self::GetVehicle().HasControl() && Self::GetVehicle().GetNetworkObjectId() == object_id)
		{
			reason = BlockReason::OwnVehicle;
			return true;
		}

		return false;
	}

	// the player object of a player can only be synced or removed by that player
	static bool IsForeignPlayerObject(Player sender, std::uint16_t object_id)
	{
		auto object = Pointers.GetNetObjectById(object_id);
		return object && object->m_ObjectType == rage::netObject::Type::PLAYER && sender && object->m_OwnerId != sender.GetId();
	}

	// players never delete their own player object while in the session (the game cleans it up when they leave);
	// attackers do, to re-create it with crafted ped data
	static bool IsPlayerObject(std::uint16_t object_id)
	{
		auto object = Pointers.GetNetObjectById(object_id);
		return object && object->m_ObjectType == rage::netObject::Type::PLAYER;
	}

	static void AddDetection(std::string_view what, Player sender, BlockReason reason)
	{
		switch (reason)
		{
		case BlockReason::BadObjectType: Detections::Add(sender, DetectionLevel::Certain, "invalid object type"); break;
		case BlockReason::PlayerObjectRemoval: Detections::Add(sender, DetectionLevel::Certain, "removal of a player object"); break;
		case BlockReason::OwnPed:
			// same reason text as the deletion check in ReceiveNetMessage, so one attack counts once
			if (what == "remove")
				Detections::Add(sender, DetectionLevel::Certain, "deleting our player");
			else
				Detections::Add(sender, DetectionLevel::Strong, "taking over our player");
			break;
		case BlockReason::PlayerObjectNotOwnedBySender: Detections::Add(sender, DetectionLevel::Strong, "syncing another player's player object"); break;
		// no points: happens in normal play when a player leaves and another player's game reuses the id of an object
		// that is still ours (the sender then syncs it several times a second for minutes)
		case BlockReason::ObjectTypeMismatch: Detections::Add(sender, DetectionLevel::None, "object type mismatch"); break;
		case BlockReason::OwnVehicle: Detections::Add(sender, DetectionLevel::Weak, "taking over our vehicle"); break;
		default: break;
		}
	}

	// a type mismatch repeats with every sync of that object, so log each sender at most once per 10 seconds per object, with what we
	// have under that id
	static void LogTypeMismatch(Player sender, std::uint16_t object_id, rage::netObject* object, std::uint16_t object_type)
	{
		static std::array<std::pair<std::uint16_t, std::chrono::steady_clock::time_point>, 256> last_logs{};
		auto& last_log = last_logs[static_cast<std::uint8_t>(sender.GetId())];
		auto now = std::chrono::steady_clock::now();
		if (last_log.first == object_id && now - last_log.second < std::chrono::seconds(10))
			return;
		last_log = {object_id, now};

		Player owner = object->m_OwnerId >= 0 && object->m_OwnerId < 32 ? Player(static_cast<std::uint8_t>(object->m_OwnerId)) : Player();
		LOGF(WARNING, "Blocked clone sync for object {} from {}: type {}, but ours is type {} owned by {}", object_id, GetSenderName(sender), object_type, static_cast<int>(object->m_ObjectType), owner.IsValid() ? owner.GetName() : std::format("nobody in the session ({})", object->m_OwnerId));
	}

	// the previous owner of a vehicle we took keeps syncing it in bursts, so log each sender at most once per 10 seconds
	static void LogPreviousOwner(const char* what, Player sender, std::uint16_t object_id)
	{
		static std::array<std::chrono::steady_clock::time_point, 256> last_logs{};
		auto& last_log = last_logs[static_cast<std::uint8_t>(sender.GetId())];
		auto now = std::chrono::steady_clock::now();
		if (now - last_log < std::chrono::seconds(10))
			return;
		last_log = now;
		LOGF(WARNING, "Blocked clone {} for object {} from {}: they owned our vehicle before we took control (no points)", what, object_id, GetSenderName(sender));
	}

	static void LogBlocked(const char* what, Player sender, std::uint16_t object_id, BlockReason reason, bool log = true)
	{
		NetRecorder::Record(sender, NetRecorder::Kind::Blocked, object_id, static_cast<std::uint32_t>(reason));
		// still refused while we control the vehicle, but not an attack
		if (reason == BlockReason::OwnVehicle && SyncProtections::IsPreviousOwner(sender, object_id))
		{
			LogPreviousOwner(what, sender, object_id);
			return;
		}
		if (log)
			LOGF(WARNING, "Blocked clone {} for object {} from {} (reason {})", what, object_id, GetSenderName(sender), static_cast<std::uint32_t>(reason));
		// the weak and no-points ones (see AddDetection)
		bool serious = reason != BlockReason::ObjectTypeMismatch && reason != BlockReason::OwnVehicle;
		NetRecorder::DumpBlocked("blocked clone message", sender, std::format("clone {} reason {}", what, static_cast<std::uint32_t>(reason)), serious);
		AddDetection(what, sender, reason);
	}

	void Network::HandleCloneCreate(CNetworkObjectMgr* mgr, CNetGamePlayer* source, CNetGamePlayer* target, std::uint16_t object_type, std::uint16_t object_id, std::uint16_t object_flags, rage::datBitBuffer* buffer, std::uint32_t timestamp)
	{
		Player sender = source;
		NetRecorder::Record(sender, NetRecorder::Kind::CloneCreate, object_id, object_type);

		if (object_type > MAX_OBJECT_TYPE)
		{
			LogBlocked("create", sender, object_id, BlockReason::BadObjectType);
			return;
		}

		if (BlockReason reason; TargetsOurEntity(object_id, reason))
		{
			LogBlocked("create", sender, object_id, reason);
			return;
		}

		if (IsPedSpam(sender, object_type, object_id))
			return;

		SyncProtections::SetLastOwner(object_id, sender);
		SyncProtections::SenderScope scope(sender);
		BaseHook::Get<Network::HandleCloneCreate, DetourHook<decltype(&Network::HandleCloneCreate)>>()->Original()(mgr, source, target, object_type, object_id, object_flags, buffer, timestamp);
	}

	int Network::HandleCloneSync(CNetworkObjectMgr* mgr, CNetGamePlayer* source, CNetGamePlayer* target, std::uint16_t object_type, std::uint16_t object_id, rage::datBitBuffer* buffer, std::uint16_t sequence, std::uint32_t timestamp)
	{
		constexpr int ACK_FAIL = 1; // also makes the game skip the rest of this packet

		Player sender = source;

		if (object_type > MAX_OBJECT_TYPE)
		{
			LogBlocked("sync", sender, object_id, BlockReason::BadObjectType);
			return ACK_FAIL;
		}

		if (auto object = Pointers.GetNetObjectById(object_id); object && static_cast<std::uint16_t>(object->m_ObjectType) != object_type)
		{
			LogTypeMismatch(sender, object_id, object, object_type);
			LogBlocked("sync", sender, object_id, BlockReason::ObjectTypeMismatch, false);
			return ACK_FAIL;
		}

		if (BlockReason reason; TargetsOurEntity(object_id, reason))
		{
			LogBlocked("sync", sender, object_id, reason);
			return ACK_FAIL;
		}

		if (IsForeignPlayerObject(sender, object_id))
		{
			LogBlocked("sync", sender, object_id, BlockReason::PlayerObjectNotOwnedBySender);
			return ACK_FAIL;
		}

		SyncProtections::SetLastOwner(object_id, sender);
		SyncProtections::SenderScope scope(sender);
		return BaseHook::Get<Network::HandleCloneSync, DetourHook<decltype(&Network::HandleCloneSync)>>()->Original()(mgr, source, target, object_type, object_id, buffer, sequence, timestamp);
	}

	void Network::HandleCloneRemove(CNetworkObjectMgr* mgr, CNetGamePlayer* source, CNetGamePlayer* target, std::uint16_t object_id, int ownership_token)
	{
		Player sender = source;

		if (BlockReason reason; TargetsOurEntity(object_id, reason))
		{
			LogBlocked("remove", sender, object_id, reason);
			return;
		}

		if (IsPlayerObject(object_id))
		{
			LogBlocked("remove", sender, object_id, BlockReason::PlayerObjectRemoval);
			return;
		}

		SyncProtections::SetLastOwner(object_id, Player());
		BaseHook::Get<Network::HandleCloneRemove, DetourHook<decltype(&Network::HandleCloneRemove)>>()->Original()(mgr, source, target, object_id, ownership_token);
	}
}
/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Affero General Public License as published by the
 * Free Software Foundation; either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
 * for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */


#include "EnhancedSupport.h"
#include "AccountMgr.h"
#include "Common.h"
#include "Config.h"
#include "GameTime.h"
#include "Log.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "StringFormat.h"
#include "Util.h"
#include "WardenCheckMgr.h"
#include "World.h"
#include "WorldConfig.h"
#include "WorldSession.h"

#include <atomic>
#include <mutex>
#include <string>

// Optional integration: relay Warden bans and kicks to Discord via mod-chat-transmitter.
#if __has_include("mod-chat-transmitter/src/ChatTransmitter.h")
#include "mod-chat-transmitter/src/ChatTransmitter.h"
#define HAS_CHAT_TRANSMITTER 1
#endif

namespace
{
    // Atomic: the penalty hook can run on map update threads.
    std::atomic<bool> _wardenAlertEnabled{false};

    std::mutex _lastAlertMutex;
    uint32 _lastAlertAccount = 0;
    uint64 _lastAlertTime = 0;

    // Packets a client had already queued are still handled after the penalty
    // and can fail again, so one penalty may trigger the hook several times. A
    // kicked client usually relogs straight into the same check, so kicks are
    // collapsed over a longer window.
    bool IsRepeatedAlert(uint32 accountId, uint64 window)
    {
        uint64 const now = static_cast<uint64>(GameTime::GetGameTime().count());
        std::lock_guard<std::mutex> guard(_lastAlertMutex);
        if (_lastAlertAccount == accountId && now < _lastAlertTime + window)
            return true;

        _lastAlertAccount = accountId;
        _lastAlertTime = now;
        return false;
    }
}

namespace EnhancedSupport
{
    void LoadWardenAlertConfig()
    {
        _wardenAlertEnabled.store(sConfigMgr->GetOption<bool>("EnhancedSupport.WardenAlert.Enable", false));
    }

    bool IsWardenAlertEnabled()
    {
        return _wardenAlertEnabled.load(std::memory_order_relaxed);
    }
}

class EnhancedSupportWardenAlert : public SessionScript
{
public:
    EnhancedSupportWardenAlert() : SessionScript("EnhancedSupportWardenAlert", {
        SESSIONHOOK_ON_WARDEN_PENALTY
    }) { }

    void OnWardenPenalty(WorldSession* session, uint16 checkId, WardenActions action, std::string const& reason) override
    {
        if (action == WARDEN_ACTION_LOG || !EnhancedSupport::IsEnabled() || !EnhancedSupport::IsWardenAlertEnabled())
            return;

        bool const isBan = action == WARDEN_ACTION_BAN;
        uint32 const accountId = session->GetAccountId();
        if (IsRepeatedAlert(accountId, isBan ? MINUTE : 10 * MINUTE))
            return;

        std::string accountName;
        AccountMgr::GetName(accountId, accountName);

        // A client can fail a check before it has a character in the world.
        Player const* player = session->GetPlayer();
        std::string const character = player
            ? Acore::StringFormat("{} (level {})", player->GetName(), player->GetLevel())
            : "none in world";

        std::string const check = checkId > 0 ? Acore::StringFormat(" (check {})", checkId) : "";

#ifdef HAS_CHAT_TRANSMITTER
        // The core only identifies a failed handshake by its reason text.
        std::string const handshake = reason.starts_with("Request hash reply")
            ? "\n🤝 Failed the Warden handshake at login, no check ID" : "";
#endif

        if (!isBan)
        {
            LOG_INFO("module.enhancedsupport",
                "WardenAlert: account {} ({}) kicked by Warden - character: {}, IP: {}, reason: {}{}",
                accountName, accountId, character, session->GetRemoteAddress(), reason, check);

#ifdef HAS_CHAT_TRANSMITTER
            std::string const note = Acore::StringFormat(
                "⚠️ **Warden kick** — **{}** (account {})\n"
                "👤 Character: {}\n"
                "🌐 IP: {}\n"
                "🔎 Reason: {}{}{}",
                accountName, accountId, character, session->GetRemoteAddress(), reason, check, handshake);
            sChatTransmitter->QueueNotification("ChatFilter", note);
#endif
            return;
        }

        uint32 const banSeconds = sWorld->getIntConfig(CONFIG_WARDEN_CLIENT_BAN_DURATION);
        std::string const duration = banSeconds > 0 ? secsToTimeString(banSeconds, true) : "permanent";

        LOG_INFO("module.enhancedsupport",
            "WardenAlert: account {} ({}) banned by Warden - character: {}, IP: {}, duration: {}, reason: {}{}",
            accountName, accountId, character, session->GetRemoteAddress(), duration, reason, check);

#ifdef HAS_CHAT_TRANSMITTER
        std::string const note = Acore::StringFormat(
            "⛔ **Warden ban** — **{}** (account {})\n"
            "👤 Character: {}\n"
            "🌐 IP: {}\n"
            "🕓 Duration: {}\n"
            "🔎 Reason: {}{}{}",
            accountName, accountId, character, session->GetRemoteAddress(), duration, reason, check, handshake);
        sChatTransmitter->QueueNotification("ChatFilter", note);
#endif
    }
};

void AddEnhancedSupportWardenAlertScripts()
{
    new EnhancedSupportWardenAlert();
}

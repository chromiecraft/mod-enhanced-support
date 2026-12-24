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

#ifndef MOD_ENHANCED_SUPPORT_H
#define MOD_ENHANCED_SUPPORT_H

#include "Define.h"

#include <string>
#include <string_view>
#include <vector>

class ChatHandler;

// Shared module API. State lives in mod_enhanced_support.cpp; the command
// script (cs_enhanced_support.cpp) reaches it through these functions.
namespace EnhancedSupport
{
    // Checks, or with redeem also performs, an item recovery the website sells: the
    // character pays the row's vendor copper and disenchant materials from their bags,
    // online or offline, and the item is mailed. Reports the outcome through handler.
    bool RedeemRecovery(ChatHandler* handler, uint32 recoveryId, uint32 ownerGuid, std::string const& ownerName, bool redeem);

    void LoadConfig();
    void LoadKeywords();

    // Canonical (trimmed + lowercased) form used for storage and matching.
    std::string NormalizeKeyword(std::string_view input);

    std::vector<std::string> const& GetKeywords();
    bool HasKeyword(std::string const& normalized);
    void AddKeyword(std::string const& normalized);
    void RemoveKeyword(std::string const& normalized);

    // Weak keywords for the scored pass: contextual words that add points next
    // to a real keyword hit but never act alone. Stored and managed like the
    // mail keywords (auth DB table enhanced_support_weak_keywords).
    void LoadWeakKeywords();
    std::vector<std::string> const& GetWeakKeywords();
    bool HasWeakKeyword(std::string const& normalized);
    void AddWeakKeyword(std::string const& normalized);
    void RemoveWeakKeyword(std::string const& normalized);

    // Email substrings matched against an account's email at character creation.
    // Stored and matched like keywords (trimmed, lowercased, case-insensitive substring).
    void LoadEmailPatterns();
    std::vector<std::string> const& GetEmailPatterns();
    bool GetEmailFilterEnabled();
    bool HasEmailPattern(std::string const& normalized);
    void AddEmailPattern(std::string const& normalized);
    void RemoveEmailPattern(std::string const& normalized);

    // Current active settings (for the .support info command).
    bool IsEnabled();
    uint8 GetMailFilterAction();
    std::string_view GetMailFilterActionName();
    std::string const& GetMailFilterMessage();
    bool GetMailSkipSameAccount();
    uint8 GetChatFilterAction();
    std::string_view GetChatFilterActionName();
    uint8 GetAggressiveMaxLevel();

    // Scored pass: points needed to act (0 = pass disabled), and the points per
    // signal - the required keyword hit, a URL/search marker, each weak keyword
    // (with a cap) and each extra copy of the same message (with a cap).
    uint32 GetScoreThreshold();
    uint32 GetScoreKeywordPoints();
    uint32 GetScoreMarkerPoints();
    uint32 GetScoreDiscordInvitePoints();
    uint32 GetScoreWeakKeywordPoints();
    uint32 GetScoreWeakKeywordMaxPoints();
    uint32 GetScoreRepeatCopyPoints();
    uint32 GetScoreRepeatCopyMaxPoints();

    // Cross-message chat window: max lines kept per sender, and how long (seconds)
    // a line stays in the window. Both 0 when the windowed pass is disabled.
    uint32 GetChatWindowSize();
    uint32 GetChatWindowSeconds();

    // Repetition pass: how many copies of the same message within how many
    // seconds trigger it (Count < 2 or Seconds 0 disables the pass), and the
    // minimum collapsed-text length a message needs to be counted.
    uint32 GetChatRepeatCount();
    uint32 GetChatRepeatSeconds();
    uint32 GetChatRepeatMinLength();

    // Party-invite spam filter: action scale, the level cap it watches (0 = all
    // levels), and the rate threshold (more than Count invites within Seconds).
    uint8 GetInviteFilterAction();
    std::string_view GetInviteFilterActionName();
    uint8 GetInviteMaxLevel();
    uint32 GetInviteRateCount();
    uint32 GetInviteRateSeconds();

    std::string const& GetBanAuthor();

    // Money threshold (in copper) at/above which mail is logged; 0 disables the check.
    uint32 GetGoldFilterThreshold();

    // Level gap between a looted item's required level and the looter's level at/above
    // which the loot is logged; 0 disables the check.
    uint32 GetLootFilterLevelGap();

    // Bitmask of loot sources the check watches (1 creature, 2 gameobject, 4 container,
    // 8 corpse, 16 player); 0 watches every source.
    uint32 GetLootFilterSources();

    // Highest looter level the loot check applies to; 0 means no cap (all levels).
    uint8 GetLootFilterMaxLevel();

    // Seconds of inactivity before a looter's batched Discord loot notification is
    // sent; 0 sends one notification per item (no batching).
    uint32 GetLootBatchSeconds();

    // Auction filter: highest item quality flagged (0 grey, 1 white, ...; < 0 disables
    // the check), the price (copper) at/above which a match is flagged, whether every
    // grey item is flagged regardless of price, the grey-specific price (copper) at/above
    // which grey items are flagged (0 = off), and whether listings are flagged too or
    // only completed sales.
    int32 GetAuctionFilterMaxQuality();
    uint32 GetAuctionFilterMinPrice();
    bool GetAuctionFilterAlwaysLogGrey();
    uint32 GetAuctionFilterGreyMinPrice();
    bool GetAuctionFilterOnListing();

    // Auction filter vendor rule: flag items NPC vendors sell for gold when priced at
    // this many times the vendor price or more (0 disables), and only at/above the
    // given minimum price (copper).
    uint32 GetAuctionFilterVendorMultiplier();
    uint32 GetAuctionFilterVendorMinPrice();

    // Seconds of inactivity before a seller's batched Discord auction notification is
    // sent; 0 sends one notification per auction (no batching).
    uint32 GetAuctionBatchSeconds();

    // Formats a copper amount as a "Xg Ys Zc" string.
    std::string FormatMoney(uint32 copper);

    // Dormant-login detection: report (server log + Discord) when an account
    // logs in after at least Days of inactivity from an IP outside its
    // last-known /IpMaskBits range. With BanMinutes at 0 that is detection
    // only; above 0 the account is locked (mail/trade/AH refused), warned to
    // open a ticket, and permanently banned once the minutes run out. State
    // lives in dormant_login.cpp; LoadConfig() calls LoadDormantLoginConfig().
    void LoadDormantLoginConfig();
    uint32 GetDormantLoginDays();
    uint32 GetDormantLoginIpMaskBits();
    uint32 GetDormantLoginBanMinutes();

    // Whether reports name the country (and city) of the IPs involved, with a
    // flag emoji on Discord. Off skips the IP2Location lookup entirely.
    bool GetDormantLoginShowCountry();

    // How closely the new IP must match the last-known one's location for the
    // lock and ban to be waived: 0 never, 1 same country, 2 same country and
    // region. The report goes out either way.
    uint32 GetDormantLoginBanSkipLocation();

    // Same levels as BanSkipLocation, but for the Discord note: a matching
    // location keeps the report in the server log only. Never hides a lock.
    uint32 GetDormantLoginDiscordSkipLocation();

    // How often the red lock warning is repeated to a locked player while they
    // stay online, in seconds; 0 warns only at login and on blocked actions.
    uint32 GetDormantLoginWarnSeconds();

    // Shared-IP alert: report (server log + Discord) when this many distinct
    // accounts reach the world from one IP within WindowMinutes, dormant or not.
    // 0 disables. Detection only. Lives in dormant_login.cpp, which owns the
    // world-login hook.
    uint32 GetSharedIpAccounts();
    uint32 GetSharedIpWindowMinutes();

    // Whether a shared-IP report also counts the failed logins from that IP in
    // the window (auth DB logs_ip_actions, looked up only once the threshold is
    // crossed). Needs WrongPass.Logging in authserver.conf.
    bool GetSharedIpCountFailedLogins();

    // Minutes without a new account after which the shared-IP alert is
    // followed by an updated total of the accounts that joined since.
    uint32 GetSharedIpQuietMinutes();

    // IPs exempt from the shared-IP alert (known households and the like), kept
    // in the auth DB table enhanced_support_shared_ip_whitelist. An entry is an
    // IPv4 address, an IPv4 CIDR range no wider than /16, or an exact IPv6
    // address. Normalize turns user input into the stored form and fails on
    // anything else; Add and Remove return false when the entry already exists
    // or is missing.
    struct SharedIpWhitelistEntry
    {
        std::string ip;
        std::string note;
        std::string addedBy;
    };

    void LoadSharedIpWhitelist();
    std::vector<SharedIpWhitelistEntry> GetSharedIpWhitelist();
    bool NormalizeSharedIpWhitelistEntry(std::string_view input, std::string& normalized);
    bool AddSharedIpWhitelistEntry(std::string const& normalized, std::string const& note, std::string const& addedBy);
    bool RemoveSharedIpWhitelistEntry(std::string const& normalized);

    // Warden alert: report (server log + Discord) when Warden bans or kicks an account.
    // Lives in warden_alert.cpp; LoadConfig() calls LoadWardenAlertConfig().
    void LoadWardenAlertConfig();
    bool IsWardenAlertEnabled();

    // Arena telemetry (cheat detection): raw cast/aura/position events from live
    // arena matches, written to the characters DB table enhanced_support_arena_events
    // for offline reaction-time and facing analysis. State lives in
    // arena_telemetry.cpp; LoadConfig() calls LoadArenaTelemetryConfig().
    void LoadArenaTelemetryConfig();
    bool GetArenaTelemetryEnabled();
    bool GetArenaTelemetryRatedOnly();
    uint32 GetArenaTelemetryPositionSampleMs();
    uint32 GetArenaTelemetryRetentionDays();
    bool GetArenaTelemetryAutoCheck();
    uint32 GetArenaTelemetrySuspectReactionMs();
    uint32 GetArenaTelemetrySuspectMinEvents();
    uint32 GetArenaTelemetrySuspectPercent();

    // Per-player result of analyzing one match's telemetry. Reaction figures are
    // milliseconds, reduced by the player's latency at the response; -1 means no
    // data. "Fast" counts reactions at or below the suspect threshold. A player
    // is suspicious when their fast reactions reach the configured minimum count
    // and share (see the ArenaTelemetry.Suspect.* options). Only interrupts,
    // dispels, CC breaks and trinket-answer CC feed the flag; DoT reapplies, cast
    // cadence and failed casts are informational (DoT expiry is predictable via
    // timer addons, APM varies by spec).
    struct ArenaTelemetryPlayerReport
    {
        uint32 guidLow = 0;
        uint8 team = 0;
        uint32 interrupts = 0;      // interrupt casts matched to an enemy cast bar
        uint32 fastInterrupts = 0;
        int32 minInterruptMs = -1;
        int32 medianInterruptMs = -1;
        uint32 dispels = 0;         // dispel casts matched to a dispellable aura on their target
        uint32 fastDispels = 0;
        int32 minDispelMs = -1;
        int32 medianDispelMs = -1;
        uint32 ccBreaks = 0;        // trinket/immunity casts matched to CC that just landed on them
        uint32 fastCCBreaks = 0;
        int32 minCCBreakMs = -1;
        int32 medianCCBreakMs = -1;
        uint32 trinketCCs = 0;      // CC thrown at an enemy right after that enemy's trinket/immunity cast
        uint32 fastTrinketCCs = 0;
        int32 minTrinketCCMs = -1;
        int32 medianTrinketCCMs = -1;
        uint32 dotReapplies = 0;    // DoT casts matched to that DoT expiring or being dispelled on the target
        uint32 fastDotReapplies = 0;
        int32 minDotReapplyMs = -1;
        int32 medianDotReapplyMs = -1;
        uint32 casts = 0;           // successful non-triggered casts
        int32 apm = -1;             // casts per minute over the match; -1 when the match is too short
        int32 medianCastGapMs = -1; // spacing between consecutive casts, gaps over 10s excluded
        int32 castGapIqrMs = -1;    // interquartile range of those gaps; near-zero spread suggests scripting
        uint32 failedCasts = 0;     // server-rejected cast attempts (client-side rejections are invisible)
        uint32 failedNothingToDispel = 0;
        uint32 failedLos = 0;
        uint32 failedRange = 0;     // out of range or wrong facing
        uint32 fakeCasts = 0;       // own casts cancelled by the player (jukes thrown)
        uint32 fakeCastBites = 0;   // interrupts thrown right after an enemy fake cast (jukes bitten)
        uint32 avgLatencyMs = 0;
        bool suspicious = false;
    };

    // Analyzes a finished match from the DB (falls back to the in-memory buffer
    // of a still-running match). Synchronous; intended for the .support command.
    std::vector<ArenaTelemetryPlayerReport> CheckArenaMatch(uint32 matchId);

    // Analyzes a match recorded by mod-arena-replay by decoding its stored
    // packet stream (character_arena_replays) into telemetry events and running
    // the same analysis as CheckArenaMatch. Coarser than live telemetry:
    // timestamps have world-tick resolution and are not latency-adjusted, and
    // the failed-cast and juke figures are always zero (not recoverable from
    // packet data). Returns empty and sets error when the replay is missing or
    // unusable.
    std::vector<ArenaTelemetryPlayerReport> CheckArenaReplay(uint32 replayId, std::string& error);

    // Highest valid mail filter action value.
    uint8 GetMaxMailFilterAction();

    // Runtime-only override of the mail filter action; reverts to config on reload.
    void SetMailFilterAction(uint8 action);
}

#endif // MOD_ENHANCED_SUPPORT_H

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
#include "AuctionHouseMgr.h"
#include "BanMgr.h"
#include "CharacterCache.h"
#include "Chat.h"
#include "Config.h"
#include "Creature.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "GameObject.h"
#include "GameTime.h"
#include "GitRevision.h"
#include "Group.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "Log.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include "ObjectGuid.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "Realm.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "SocialMgr.h"
#include "StringConvert.h"
#include "StringFormat.h"
#include "TaskScheduler.h"
#include "Timer.h"
#include "Util.h"
#include "World.h"
#include "WorldSession.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <ctime>
#include <deque>
#include <limits>
#include <unordered_map>
#include <unordered_set>

// Optional integration: relay blocked-mail events to Discord via mod-chat-transmitter.
#if __has_include("mod-chat-transmitter/src/ChatTransmitter.h")
#include "mod-chat-transmitter/src/ChatTransmitter.h"
#define HAS_CHAT_TRANSMITTER 1
#endif

namespace
{
    // What to do when content matches a filtered keyword. Higher values block
    // the content and escalate the punishment. Shared by the mail and chat filters.
    enum MailFilterAction : uint8
    {
        MAIL_FILTER_DISABLED    = 0,
        MAIL_FILTER_NOTIFY      = 1,
        MAIL_FILTER_KICK        = 2,
        MAIL_FILTER_BAN_ACCOUNT = 3,
        MAIL_FILTER_BAN_IP      = 4,
    };

    constexpr char const* MAIL_FILTER_BAN_REASON = "Mail filter: prohibited content (advertising/scam)";
    constexpr char const* CHAT_FILTER_BAN_REASON = "Chat filter: prohibited content (advertising/scam)";
    constexpr char const* INVITE_FILTER_BAN_REASON = "Invite filter: party invite spam";

    bool _enabled = true;
    uint8 _mailFilterAction = MAIL_FILTER_DISABLED;
    std::string _mailFilterMessage;
    std::string _mailFilterBanAuthor;
    std::vector<std::string> _mailFilterKeywords;

    // Collapsed (separator-stripped, confusable-folded) forms of the same
    // keywords, index-aligned with _mailFilterKeywords, so keywords stored with
    // spaces can still match collapsed text.
    std::vector<std::string> _mailFilterKeywordsCollapsed;

    // Weak keywords for the scored pass: contextual words that add points next
    // to a real keyword hit but are far too common to act on alone ("gold",
    // "cheap", "visit us"). Stored like the mail keywords; _weakKeywords holds
    // the stored form for listing, _weakKeywordsCollapsed the index-aligned
    // collapsed form used for matching.
    std::vector<std::string> _weakKeywords;
    std::vector<std::string> _weakKeywordsCollapsed;

    // Email substrings matched against an account's email when one of its characters
    // is created. Log-only; surfaces bot/gold-seller accounts that register with
    // recognizable email patterns. Stored lowercased, like the mail keywords.
    std::vector<std::string> _emailPatterns;

    // Master switch for the email-pattern check. Defaults on, so the check is governed
    // by the pattern list unless explicitly disabled here.
    bool _emailFilterEnabled = true;

    // When set, mail between two characters on the same account (sending to your
    // own alt) skips the keyword and high-value checks entirely.
    bool _mailSkipSameAccount = false;

    // Same keyword list and action scale as the mail filter, applied to SAY/YELL/EMOTE.
    uint8 _chatFilterAction = MAIL_FILTER_DISABLED;
    std::string _chatFilterMessage;

    // Collapsed (whitespace-stripped) matching for mail and chat only runs for
    // senders at or below this level: it gates the scored pass below as well as
    // the windowed and repetition passes. 0 disables them all. Matches reuse
    // each filter's own action.
    uint8 _aggressiveMaxLevel = 0;

    // Scored pass (mail and chat): a keyword hit in the collapsed text is
    // required and scores KeywordPoints; a URL/search marker, weak keywords and
    // repeated copies add points on top, and the filter action fires once the
    // total reaches Threshold (0 disables the pass). Keeping the keyword
    // mandatory means the side signals can never act alone. The defaults
    // reproduce the previous two-signal behaviour - keyword (2) + marker (2)
    // reach the threshold (4) - with weak keywords and repetition as
    // alternative second signals.
    uint32 _scoreThreshold = 4;
    uint32 _scoreKeywordPoints = 2;
    uint32 _scoreMarkerPoints = 2;
    uint32 _scoreDiscordInvitePoints = 1;
    uint32 _scoreWeakPoints = 1;
    uint32 _scoreWeakMaxPoints = 2;
    uint32 _scoreRepeatPoints = 1;
    uint32 _scoreRepeatMaxPoints = 2;

    // Cross-message (windowed) chat matching joins a sender's recent SAY/YELL/
    // EMOTE lines and matches the combined text, to catch ads split over several
    // messages so that no single line carries a complete URL. Size is the max
    // number of lines kept per sender; Seconds is how long a line stays in the window.
    // Both must be > 0 (and Size >= 2) for the pass to run; it is additionally
    // gated by _aggressiveMaxLevel, so only low-level senders are joined.
    uint32 _chatWindowSize = 0;
    uint32 _chatWindowSeconds = 0;

    // Repetition (keyword-independent) chat matching flags a sender who blasts
    // the same line over and over: an ad with no URL and no known keyword still
    // has to repeat to reach an audience. A message is flagged when RepeatCount
    // copies of it (compared in collapsed form, so punctuation tweaks between
    // copies don't reset the count) fall within RepeatSeconds; collapsed texts
    // shorter than RepeatMinLength are ignored so repeated short exclamations
    // ("lol", "wts ore") never trigger it. RepeatCount >= 2 and RepeatSeconds > 0
    // enable the pass; it is additionally gated by _aggressiveMaxLevel, since
    // max-level players legitimately repeat trade/LFM lines.
    uint32 _chatRepeatCount = 0;
    uint32 _chatRepeatSeconds = 0;
    uint32 _chatRepeatMinLength = 10;

    // Party-invite spam filter: blocks a sender's group invites once more than
    // RateCount of them are fired within RateSeconds. Has its own action scale.
    // Only inviters at or below MaxLevel are watched (0 = every level). Invites to
    // a guildmate or to someone who has the inviter friended are never counted.
    uint8 _inviteFilterAction = MAIL_FILTER_DISABLED;
    std::string _inviteFilterMessage;
    uint8 _inviteMaxLevel = 0;
    uint32 _inviteRateCount = 0;
    uint32 _inviteRateSeconds = 0;

    // Mail carrying at least this much money (in copper) is logged (and relayed
    // to Discord). 0 disables the check. Parsed from a g/s/c money string.
    uint32 _goldFilterThresholdCopper = 0;

    // Which loot sources the loot level-gap check watches. A bitmask of the
    // LootSourceFlag bits below; set bits combine. 0 watches every source.
    enum LootSourceFlag : uint32
    {
        LOOT_SOURCE_CREATURE   = 0x01,
        LOOT_SOURCE_GAMEOBJECT = 0x02,
        LOOT_SOURCE_CONTAINER  = 0x04,
        LOOT_SOURCE_CORPSE     = 0x08,
        LOOT_SOURCE_PLAYER     = 0x10,
    };

    // Looting an item whose RequiredLevel exceeds the looter's level by at least
    // this many levels is logged (and relayed to Discord). 0 disables the check.
    // Surfaces low-level characters pulling high-level gear from world chests etc.
    uint32 _lootFilterLevelGap = 0;

    // Bitmask of LootSourceFlag values restricting which loot sources the check
    // watches. 0 watches every source (including sources of an unrecognised type).
    uint32 _lootFilterSources = 0;

    // Restricts the loot check to looters at or below this level. 0 means no cap
    // (applies to every level). Lets the check target only low-level characters.
    uint8 _lootFilterMaxLevel = 0;

    // Coalesce a looter's flagged loot into one Discord notification, flushed once
    // no further item has arrived for this many seconds (so a multi-item container
    // sends a single message). 0 sends one notification per item. Discord-only; the
    // server log keeps one line per item regardless.
    uint32 _lootBatchSeconds = 0;

    // Surfaces low-quality items auctioned for an unreasonable price - a channel
    // sometimes used to move value between characters under the guise of a normal
    // sale. Log-only; the auction is never blocked. An auction is flagged when its
    // item quality is at or below MaxQuality and its price is at or above MinPrice.
    // MaxQuality is an item quality (0 grey, 1 white, 2 green, ...); < 0 disables it.
    // Grey items have their own rules, independent of MaxQuality/MinPrice: AlwaysLogGrey
    // flags every grey item at any price, and GreyMinPrice flags grey items at/above a
    // dedicated price. Either works even when MaxQuality is off.
    int32 _auctionFilterMaxQuality = -1;
    uint32 _auctionFilterMinPriceCopper = 0;     // price (copper) at/above which a match is flagged
    bool _auctionFilterAlwaysLogGrey = false;    // flag every grey item, ignoring price
    uint32 _auctionFilterGreyMinPriceCopper = 0; // grey-specific price (copper) at/above which to flag
    bool _auctionFilterOnListing = false;        // also flag suspicious listings, not just completed sales
    uint32 _auctionBatchSeconds = 0;             // coalesce a seller's flagged auctions into one Discord notice; 0 = one per item

    // Items any NPC vendor sells for gold alone with unlimited stock have a hard price
    // ceiling, so auctioning one far above it has no real buyer. Flagged at any quality
    // when the price is >= VendorMultiplier x the vendor price and >= VendorMinPrice.
    uint32 _auctionFilterVendorMultiplier = 0;      // 0 disables the vendor rule
    uint32 _auctionFilterVendorMinPriceCopper = 0;
    // Built lazily from ObjectMgr's vendor cache (not loaded yet at config load time);
    // cleared on config reload so a `.reload config` also picks up vendor changes.
    std::unordered_set<uint32> _vendorGoldItems;
    bool _vendorGoldItemsBuilt = false;

    bool _startupNoticeEnabled = false;
    std::string _startupNoticeMessage;
    uint32 _startupNoticeDelaySeconds = 5;

    std::string ToLowerAscii(std::string_view input)
    {
        std::string out;
        out.reserve(input.size());
        for (char c : input)
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));

        return out;
    }

    // Reads a config option as a money amount: a g/s/c string ("100g", "50g 30s")
    // like the .send money command, or a bare number of copper. Returns 0 for a
    // non-positive or unparseable value.
    uint32 ParseMoneyOption(std::string const& name)
    {
        std::string const raw = ToLowerAscii(sConfigMgr->GetOption<std::string>(name, "0"));
        Optional<int32> const parsed = raw.find_first_of("gsc") != std::string::npos
            ? MoneyStringToMoney(raw)
            : Acore::StringTo<int32>(raw);
        if (!parsed)
        {
            LOG_WARN("module.enhancedsupport", "Could not parse {} = \"{}\"; treating as 0.", name, raw);
            return 0;
        }

        return *parsed > 0 ? static_cast<uint32>(*parsed) : 0;
    }

    // Folds common leetspeak/look-alike substitutions back to letters so that
    // digit-evaded spam (".c0m", "g0ld", "dotn3t") reads as its plain form. Input
    // is expected lowercased. Used only by the level-gated collapsed passes, where
    // the extra false-positive risk of digit folding is bounded; the strict pass
    // keeps matching the text verbatim.
    std::string FoldConfusables(std::string const& input)
    {
        std::string out;
        out.reserve(input.size());
        for (char c : input)
        {
            switch (c)
            {
                case '0': out.push_back('o'); break;
                case '1': out.push_back('i'); break;
                case '3': out.push_back('e'); break;
                case '4': out.push_back('a'); break;
                case '5': out.push_back('s'); break;
                case '7': out.push_back('t'); break;
                case '8': out.push_back('b'); break;
                case '9': out.push_back('g'); break;
                case '$': out.push_back('s'); break;
                case '@': out.push_back('a'); break;
                case '|': out.push_back('i'); break;
                default:  out.push_back(c);   break;
            }
        }

        return out;
    }

    // Returns the first keyword contained in the text (case-insensitive), or
    // empty if the text is clean.
    std::string FindMatchingKeyword(std::string const& text)
    {
        std::string const haystack = ToLowerAscii(text);
        for (std::string const& keyword : _mailFilterKeywords)
        {
            if (haystack.find(keyword) != std::string::npos)
                return keyword;
        }

        return {};
    }

    // Returns the first email pattern contained in the address (case-insensitive),
    // or empty if none match.
    std::string FindMatchingEmailPattern(std::string const& email)
    {
        std::string const haystack = ToLowerAscii(email);
        for (std::string const& pattern : _emailPatterns)
        {
            if (haystack.find(pattern) != std::string::npos)
                return pattern;
        }

        return {};
    }

    // Drops whitespace and separator noise, keeping only letters, digits and
    // dots. Digits must survive for FoldConfusables; dots must survive so
    // HasUrlMarker can still see ".com". Catches ads interleaved with
    // punctuation between every letter, not just spaced-out ones.
    std::string StripSeparators(std::string const& input)
    {
        std::string out;
        out.reserve(input.size());
        for (char c : input)
        {
            unsigned char const uc = static_cast<unsigned char>(c);
            if (std::isalnum(uc) || c == '.' || c == '$' || c == '@' || c == '|')
                out.push_back(c);
        }

        return out;
    }

    // Canonical collapsed form used by the scored and repetition passes:
    // lowercased, separator noise dropped, look-alike characters folded.
    std::string CollapseText(std::string const& input)
    {
        return FoldConfusables(StripSeparators(ToLowerAscii(input)));
    }

    // Returns the first keyword whose collapsed form appears in the collapsed
    // text (in stored form, for reporting), or empty. Counterpart of
    // FindMatchingKeyword for the scored pass: a keyword stored with spaces or
    // separators can only match collapsed text after being collapsed too.
    std::string FindCollapsedKeyword(std::string const& collapsed)
    {
        for (std::size_t i = 0; i < _mailFilterKeywordsCollapsed.size(); ++i)
        {
            std::string const& needle = _mailFilterKeywordsCollapsed[i];
            if (!needle.empty() && collapsed.find(needle) != std::string::npos)
                return _mailFilterKeywords[i];
        }

        return {};
    }

    // Returns every weak keyword whose collapsed form appears in the collapsed
    // text, in stored form for reporting.
    std::vector<std::string> FindWeakKeywordHits(std::string const& collapsed)
    {
        std::vector<std::string> hits;
        for (std::size_t i = 0; i < _weakKeywordsCollapsed.size(); ++i)
        {
            std::string const& needle = _weakKeywordsCollapsed[i];
            if (!needle.empty() && collapsed.find(needle) != std::string::npos)
                hits.push_back(_weakKeywords[i]);
        }

        return hits;
    }

    // Returns the web/contact marker carried by the (collapsed) text, or empty.
    // Search callouts count too: ads that avoid writing a URL entirely ("just
    // google X", "type X into the search engine") still have to tell the reader
    // where to look, and that instruction is the contact vector. A side signal
    // of the scored pass; a collapsed keyword hit alone (a despaced phrase can
    // fuse into a real word) isn't enough to act.
    std::string_view FindUrlMarker(std::string const& collapsed)
    {
        // "discord" is deliberately not a marker: guild recruitment legitimately
        // says "join our discord", and a keyword hit on top of that would ban
        // the advertiser.
        static constexpr std::array<std::string_view, 13> markers =
        {
            "http", "www", "wvvw", "web", ".com", ".net", ".org", "dotcom", "dotnet", "dotorg",
            "google", "youtube", "searchengine"
        };

        for (std::string_view marker : markers)
        {
            if (collapsed.find(marker) != std::string::npos)
                return marker;
        }

        return {};
    }

    // Removes Discord invite links (with any http(s)/www prefix) from the
    // collapsed text, so their "http" doesn't count as a full web marker.
    // Sets found when at least one was removed.
    std::string StripDiscordInvites(std::string const& collapsed, bool& found)
    {
        static constexpr std::array<std::string_view, 3> domains = { "discordapp.com", "discord.com", "discord.gg" };

        std::string out = collapsed;
        found = false;
        for (std::string_view domain : domains)
        {
            std::size_t pos;
            while ((pos = out.find(domain)) != std::string::npos)
            {
                std::size_t start = pos;
                if (start >= 4 && out.compare(start - 4, 4, "www.") == 0)
                    start -= 4;

                if (start >= 5 && out.compare(start - 5, 5, "https") == 0)
                    start -= 5;
                else if (start >= 4 && out.compare(start - 4, 4, "http") == 0)
                    start -= 4;

                out.erase(start, pos + domain.size() - start);
                found = true;
            }
        }

        return out;
    }

    // Scored pass shared by the mail and chat filters, replacing the old
    // two-signal (keyword AND marker) gate with a point total. A keyword hit in
    // the collapsed text is required and scores points; a URL/search marker,
    // weak keywords and repeated copies add more, and the filter acts once the
    // total reaches the threshold. The keyword stays mandatory because a
    // despaced normal phrase can fuse into a real word - the side signals
    // corroborate the keyword, they never act alone. Only runs for low-level
    // senders. Returns a score breakdown for the log/notification, or empty.
    std::string FindScoredMatch(Player* player, std::string const& text, uint32 repeatCopies = 0)
    {
        if (_scoreThreshold == 0 || _aggressiveMaxLevel == 0 || player->GetLevel() > _aggressiveMaxLevel)
            return {};

        std::string const collapsed = CollapseText(text);

        std::string const keyword = FindCollapsedKeyword(collapsed);
        if (keyword.empty())
            return {};

        uint32 score = _scoreKeywordPoints;
        std::string breakdown = Acore::StringFormat("keyword '{}' +{}", keyword, _scoreKeywordPoints);

        // Raid and guild recruitment routinely carries a Discord invite, so an
        // invite alone scores less than other web markers.
        bool hasDiscordInvite = false;
        std::string_view const marker = FindUrlMarker(StripDiscordInvites(collapsed, hasDiscordInvite));
        if (!marker.empty())
        {
            score += _scoreMarkerPoints;
            breakdown += Acore::StringFormat(", marker '{}' +{}", marker, _scoreMarkerPoints);
        }
        else if (hasDiscordInvite && _scoreDiscordInvitePoints != 0)
        {
            score += _scoreDiscordInvitePoints;
            breakdown += Acore::StringFormat(", discord invite +{}", _scoreDiscordInvitePoints);
        }

        std::vector<std::string> const weakHits = FindWeakKeywordHits(collapsed);
        if (!weakHits.empty())
        {
            uint32 const points = std::min<uint32>(_scoreWeakMaxPoints,
                static_cast<uint32>(weakHits.size()) * _scoreWeakPoints);
            if (points != 0)
            {
                score += points;

                std::string list;
                for (std::string const& hit : weakHits)
                {
                    if (!list.empty())
                        list += "', '";
                    list += hit;
                }
                breakdown += Acore::StringFormat(", weak '{}' +{}", list, points);
            }
        }

        if (repeatCopies > 1)
        {
            uint32 const points = std::min<uint32>(_scoreRepeatMaxPoints, (repeatCopies - 1) * _scoreRepeatPoints);
            if (points != 0)
            {
                score += points;
                breakdown += Acore::StringFormat(", {} copies +{}", repeatCopies, points);
            }
        }

        if (score < _scoreThreshold)
            return {};

        return Acore::StringFormat("score {}/{}: {}", score, _scoreThreshold, breakdown);
    }

    // Cross-message chat history for the windowed pass: recent chat lines per
    // sender, pruned by age/size on insert and cleared on logout, so it stays small.
    struct TimedMessage
    {
        time_t time;
        std::string text;
    };
    std::unordered_map<ObjectGuid, std::deque<TimedMessage>> _recentChatMessages;

    void ClearChatWindow(ObjectGuid guid)
    {
        _recentChatMessages.erase(guid);
    }

    // Layer 3: reconstructs an ad split over several messages. Appends the new
    // line to the sender's window, prunes by age and size, then matches the
    // joined text with the strict and scored passes. Gated by the collapsed-pass
    // level cap (only low-level senders are joined) to limit false positives.
    // Returns the matched keyword or score breakdown, or empty.
    std::string FindWindowedMatch(Player* player, std::string const& msg)
    {
        if (_chatWindowSize < 2 || _chatWindowSeconds == 0)
            return {};

        if (_aggressiveMaxLevel == 0 || player->GetLevel() > _aggressiveMaxLevel)
            return {};

        time_t const now = GameTime::GetGameTime().count();
        std::deque<TimedMessage>& history = _recentChatMessages[player->GetGUID()];

        while (!history.empty() && now - history.front().time > static_cast<time_t>(_chatWindowSeconds))
            history.pop_front();

        history.push_back({ now, msg });
        while (history.size() > _chatWindowSize)
            history.pop_front();

        // A single line was already checked by the strict and scored passes.
        if (history.size() < 2)
            return {};

        std::string joined;
        for (TimedMessage const& entry : history)
        {
            if (!joined.empty())
                joined.push_back(' ');
            joined += entry.text;
        }

        std::string matched = FindMatchingKeyword(joined);
        if (matched.empty())
            matched = FindScoredMatch(player, joined);

        return matched;
    }

    bool RepeatFilterConfigured()
    {
        return _chatRepeatCount >= 2 && _chatRepeatSeconds != 0 && _aggressiveMaxLevel != 0;
    }

    // Recent collapsed chat lines per sender for the repetition pass. Keyed by
    // sender only, so copies spread across different channels count together.
    // Pruned by age on insert and cleared on logout or on a match.
    std::unordered_map<ObjectGuid, std::deque<TimedMessage>> _recentRepeatMessages;

    void ClearRepeatWindow(ObjectGuid guid)
    {
        _recentRepeatMessages.erase(guid);
    }

    // Layer 4 bookkeeping: records the message in the sender's repeat window and
    // returns how many copies of it (compared in collapsed form, so punctuation
    // tweaks between copies don't reset the count) the window now holds,
    // including this one. Returns 0 when the pass is off, the sender is above
    // the level gate, or the collapsed text is below the minimum length. The
    // caller applies the standalone verdict (>= _chatRepeatCount copies) and
    // feeds the count into the scored pass as a side signal.
    uint32 RecordRepeatAndCount(Player* player, std::string const& msg)
    {
        if (!RepeatFilterConfigured() || player->GetLevel() > _aggressiveMaxLevel)
            return 0;

        std::string const collapsed = CollapseText(msg);
        if (collapsed.size() < _chatRepeatMinLength)
            return 0;

        time_t const now = GameTime::GetGameTime().count();
        std::deque<TimedMessage>& history = _recentRepeatMessages[player->GetGUID()];

        while (!history.empty() && now - history.front().time > static_cast<time_t>(_chatRepeatSeconds))
            history.pop_front();

        uint32 copies = 1;
        for (TimedMessage const& entry : history)
        {
            if (entry.text == collapsed)
                ++copies;
        }

        history.push_back({ now, collapsed });

        // Hard size cap so a client flooding faster than the age pruning can
        // keep up doesn't grow the deque without bound.
        while (history.size() > 50)
            history.pop_front();

        return copies;
    }

    // Per-inviter timestamps of recent group invites, for the rate check. Pruned
    // on each invite and cleared on logout, so it stays small.
    std::unordered_map<ObjectGuid, std::deque<time_t>> _recentInvites;

    void ClearInviteWindow(ObjectGuid guid)
    {
        _recentInvites.erase(guid);
    }

    // Records an invite from `guid` now, drops entries older than the rate window,
    // and returns how many invites remain in the window (including this one).
    uint32 RecordInviteAndCount(ObjectGuid guid)
    {
        time_t const now = GameTime::GetGameTime().count();
        std::deque<time_t>& history = _recentInvites[guid];

        while (!history.empty() && now - history.front() > static_cast<time_t>(_inviteRateSeconds))
            history.pop_front();

        history.push_back(now);
        return static_cast<uint32>(history.size());
    }

    char const* QualityName(uint32 quality)
    {
        switch (quality)
        {
            case ITEM_QUALITY_POOR:     return "grey";
            case ITEM_QUALITY_NORMAL:   return "white";
            case ITEM_QUALITY_UNCOMMON: return "green";
            case ITEM_QUALITY_RARE:     return "blue";
            case ITEM_QUALITY_EPIC:     return "purple";
            default:                    return "other";
        }
    }

#ifdef HAS_CHAT_TRANSMITTER
    // Buffered underlevel-loot items for one looter, coalesced into a single
    // Discord notification. Holds only captured values (no live Player*), since
    // it is flushed up to _lootBatchSeconds after the loot happened.
    struct LootBatchItem
    {
        std::string name;
        uint32 itemId;
        uint32 count;
        uint32 requiredLevel;
        uint32 gap;
    };

    struct LootBatch
    {
        ObjectGuid sourceGuid;   // loot source; a change flushes the prior batch
        std::string header;      // looter line (name/account/IP/group)
        std::string sourceLine;  // source + location (+ teleport)
        uint32 playerLevel = 0;
        std::vector<LootBatchItem> items;
        time_t lastUpdate = 0;
    };

    std::unordered_map<ObjectGuid /*looter*/, LootBatch> _lootBatches;

    void EmitLootBatch(LootBatch const& batch)
    {
        if (batch.items.empty())
            return;

        bool const multi = batch.items.size() > 1;

        std::string itemsBlock;
        for (LootBatchItem const& it : batch.items)
        {
            if (!itemsBlock.empty())
                itemsBlock.push_back('\n');

            itemsBlock += Acore::StringFormat(
                "🎁 [{}](https://wowgaming.altervista.org/aowow/?item={}) (id {}) x{}",
                it.name, it.itemId, it.itemId, it.count);

            // For a single item the levels live in the headline; per-item gaps
            // only make sense when several items share one notification.
            if (multi)
                itemsBlock += Acore::StringFormat(" — requires {} (gap {})", it.requiredLevel, it.gap);
        }

        std::string headline;
        if (multi)
            headline = Acore::StringFormat(
                "📦 **Underlevel loot** — looter level {}, {} items",
                batch.playerLevel, batch.items.size());
        else
            headline = Acore::StringFormat(
                "📦 **Underlevel loot** — requires level {}, looter level {} (gap {})",
                batch.items.front().requiredLevel, batch.playerLevel, batch.items.front().gap);

        std::string note = Acore::StringFormat(
            "{}\n{}\n📍 Source: {}\n{}",
            headline, batch.header, batch.sourceLine, itemsBlock);
        sChatTransmitter->QueueNotification("ItemLoot", note);
    }

    // Adds one flagged item to the looter's batch (or emits immediately when
    // batching is off). A change of loot source flushes the previous batch first.
    void QueueOrBatchLoot(ObjectGuid looter, ObjectGuid sourceGuid, std::string header,
        std::string sourceLine, uint32 playerLevel, LootBatchItem item)
    {
        if (_lootBatchSeconds == 0)
        {
            LootBatch single;
            single.header = std::move(header);
            single.sourceLine = std::move(sourceLine);
            single.playerLevel = playerLevel;
            single.items.push_back(std::move(item));
            EmitLootBatch(single);
            return;
        }

        LootBatch& batch = _lootBatches[looter];
        if (!batch.items.empty() && batch.sourceGuid != sourceGuid)
        {
            EmitLootBatch(batch);
            batch = LootBatch{};
        }

        batch.sourceGuid = sourceGuid;
        batch.header = std::move(header);
        batch.sourceLine = std::move(sourceLine);
        batch.playerLevel = playerLevel;
        batch.items.push_back(std::move(item));
        batch.lastUpdate = GameTime::GetGameTime().count();
    }

    void FlushLooterLoot(ObjectGuid looter)
    {
        auto it = _lootBatches.find(looter);
        if (it == _lootBatches.end())
            return;

        EmitLootBatch(it->second);
        _lootBatches.erase(it);
    }

    // Emits and drops batches that have gone _lootBatchSeconds without a new item.
    void FlushDueLootBatches(time_t now)
    {
        for (auto it = _lootBatches.begin(); it != _lootBatches.end(); )
        {
            if (now - it->second.lastUpdate >= static_cast<time_t>(_lootBatchSeconds))
            {
                EmitLootBatch(it->second);
                it = _lootBatches.erase(it);
            }
            else
                ++it;
        }
    }

    // Buffered flagged auctions for one seller, coalesced into a single Discord
    // notification (e.g. when a seller posts many items at once). Holds only
    // captured values, since it is flushed up to _auctionBatchSeconds later.
    struct AuctionBatchItem
    {
        std::string itemName;
        uint32 itemId;
        uint32 count;
        uint32 quality;
        uint32 price;
        uint32 vendorValue;
        uint32 vendorPrice; // what an NPC vendor charges for the stack; 0 when no vendor sells it
        std::string buyer;  // formatted buyer line; empty for listings
    };

    struct AuctionBatch
    {
        std::string event;   // "listing"/"sale"; a change flushes the prior batch
        std::string header;  // seller line (name/GUID/account/IP)
        std::vector<AuctionBatchItem> items;
        time_t lastUpdate = 0;
    };

    std::unordered_map<ObjectGuid /*seller*/, AuctionBatch> _auctionBatches;

    void EmitAuctionBatch(AuctionBatch const& batch)
    {
        if (batch.items.empty())
            return;

        bool const multi = batch.items.size() > 1;

        std::string itemsBlock;
        for (AuctionBatchItem const& it : batch.items)
        {
            if (!itemsBlock.empty())
                itemsBlock.push_back('\n');

            itemsBlock += Acore::StringFormat(
                "🏷️ [{}](https://wowgaming.altervista.org/aowow/?item={}) (id {}, {}) x{} — {} (vendor value {})",
                it.itemName, it.itemId, it.itemId, QualityName(it.quality), it.count,
                EnhancedSupport::FormatMoney(it.price), EnhancedSupport::FormatMoney(it.vendorValue));

            if (it.vendorPrice)
                itemsBlock += Acore::StringFormat("\n   🏪 Sold by NPC vendors for {}", EnhancedSupport::FormatMoney(it.vendorPrice));

            if (!it.buyer.empty())
                itemsBlock += Acore::StringFormat("\n   🛒 Buyer: {}", it.buyer);
        }

        std::string const headline = multi
            ? Acore::StringFormat("🪙 **Suspicious auctions ({})** — {} items", batch.event, batch.items.size())
            : Acore::StringFormat("🪙 **Suspicious auction ({})**", batch.event);

        std::string note = Acore::StringFormat("{}\n{}\n{}", headline, batch.header, itemsBlock);
        // Reuse the ChatFilter notification alias so this routes to an already-configured
        // Discord channel without needing a new mod-chat-transmitter config entry.
        sChatTransmitter->QueueNotification("ChatFilter", note);
    }

    // Adds one flagged auction to the seller's batch (or emits immediately when
    // batching is off). A change of event kind flushes the previous batch first, so
    // listings and sales never share a notification.
    void QueueOrBatchAuction(ObjectGuid seller, std::string event, std::string header, AuctionBatchItem item)
    {
        if (_auctionBatchSeconds == 0)
        {
            AuctionBatch single;
            single.event = std::move(event);
            single.header = std::move(header);
            single.items.push_back(std::move(item));
            EmitAuctionBatch(single);
            return;
        }

        AuctionBatch& batch = _auctionBatches[seller];
        if (!batch.items.empty() && batch.event != event)
        {
            EmitAuctionBatch(batch);
            batch = AuctionBatch{};
        }

        batch.event = std::move(event);
        batch.header = std::move(header);
        batch.items.push_back(std::move(item));
        batch.lastUpdate = GameTime::GetGameTime().count();
    }

    // Emits and drops batches that have gone _auctionBatchSeconds without a new item.
    void FlushDueAuctionBatches(time_t now)
    {
        for (auto it = _auctionBatches.begin(); it != _auctionBatches.end(); )
        {
            if (now - it->second.lastUpdate >= static_cast<time_t>(_auctionBatchSeconds))
            {
                EmitAuctionBatch(it->second);
                it = _auctionBatches.erase(it);
            }
            else
                ++it;
        }
    }
#endif

    // Carries out the escalating punishment for a keyword match. The caller is
    // responsible for suppressing the offending content itself.
    void ApplyFilterAction(Player* player, uint8 action, std::string const& notifyMessage,
        char const* kickReason, char const* banReason)
    {
        switch (action)
        {
            case MAIL_FILTER_NOTIFY:
                if (!notifyMessage.empty())
                    ChatHandler(player->GetSession()).SendSysMessage(notifyMessage);
                break;
            case MAIL_FILTER_KICK:
                player->GetSession()->KickPlayer(kickReason);
                break;
            case MAIL_FILTER_BAN_ACCOUNT:
                sBan->BanAccountByPlayerName(player->GetName(), "0", banReason, _mailFilterBanAuthor);
                break;
            case MAIL_FILTER_BAN_IP:
                // Ban the account first, then the IP (BanIP also disconnects all sessions on it).
                sBan->BanAccountByPlayerName(player->GetName(), "0", banReason, _mailFilterBanAuthor);
                sBan->BanIP(player->GetSession()->GetRemoteAddress(), "0", banReason, _mailFilterBanAuthor);
                break;
            default:
                break;
        }
    }

    // True when the auction filter is configured to flag anything at all.
    bool AuctionFilterActive()
    {
        return _auctionFilterMaxQuality >= 0 || _auctionFilterAlwaysLogGrey || _auctionFilterGreyMinPriceCopper != 0
            || _auctionFilterVendorMultiplier != 0;
    }

    void BuildVendorGoldItems()
    {
        _vendorGoldItems.clear();
        for (auto const& [entry, creatureTemplate] : *sObjectMgr->GetCreatureTemplates())
            if (VendorItemData const* vendorItems = sObjectMgr->GetNpcVendorItemList(entry))
                for (VendorItem const* vendorItem : vendorItems->m_items)
                    if (vendorItem->maxcount == 0 && vendorItem->ExtendedCost == 0)
                        _vendorGoldItems.insert(vendorItem->item);

        _vendorGoldItemsBuilt = true;
    }

    // What an NPC vendor charges for `count` of `proto` (rounded up), or 0 when no
    // vendor sells it for gold alone with unlimited stock. BuyPrice buys BuyCount units.
    uint32 VendorPriceFor(ItemTemplate const* proto, uint32 count)
    {
        if (!proto || proto->BuyPrice <= 0)
            return 0;

        if (!_vendorGoldItemsBuilt)
            BuildVendorGoldItems();

        if (!_vendorGoldItems.contains(proto->ItemId))
            return 0;

        uint64 const buyCount = std::max<uint32>(proto->BuyCount, 1);
        uint64 const price = (uint64(proto->BuyPrice) * count + buyCount - 1) / buyCount;
        return static_cast<uint32>(std::min<uint64>(price, std::numeric_limits<uint32>::max()));
    }

    // True when an auction of `count` x `proto` at `price` should be flagged. Grey items
    // are checked against their own rules first (the always-on switch and the grey-specific
    // price), then vendor-sold items against their vendor price, then any item against the
    // general MaxQuality / MinPrice.
    bool IsSuspiciousAuction(ItemTemplate const* proto, uint32 count, uint32 price)
    {
        if (!proto)
            return false;

        if (_auctionFilterVendorMultiplier != 0 && price >= _auctionFilterVendorMinPriceCopper)
            if (uint32 const vendorPrice = VendorPriceFor(proto, count))
                if (uint64(price) >= uint64(vendorPrice) * _auctionFilterVendorMultiplier)
                    return true;

        if (proto->Quality == ITEM_QUALITY_POOR)
        {
            if (_auctionFilterAlwaysLogGrey)
                return true;

            if (_auctionFilterGreyMinPriceCopper != 0 && price >= _auctionFilterGreyMinPriceCopper)
                return true;
        }

        if (_auctionFilterMaxQuality < 0)
            return false;

        if (static_cast<int32>(proto->Quality) > _auctionFilterMaxQuality)
            return false;

        return price >= _auctionFilterMinPriceCopper;
    }
}

namespace EnhancedSupport
{
    std::string NormalizeKeyword(std::string_view input)
    {
        while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front())))
            input.remove_prefix(1);
        while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back())))
            input.remove_suffix(1);

        return ToLowerAscii(input);
    }

    // Keywords live in the auth DB (enhanced_support_mail_keywords) and are
    // cached here so the mail hook never hits the DB on the hot path.
    void LoadKeywords()
    {
        _mailFilterKeywords.clear();
        _mailFilterKeywordsCollapsed.clear();

        QueryResult result = LoginDatabase.Query("SELECT keyword FROM enhanced_support_mail_keywords");
        if (!result)
            return;

        do
        {
            std::string keyword = NormalizeKeyword(result->Fetch()[0].Get<std::string>());
            if (keyword.empty())
                continue;

            _mailFilterKeywordsCollapsed.push_back(CollapseText(keyword));
            _mailFilterKeywords.push_back(std::move(keyword));
        } while (result->NextRow());
    }

    std::vector<std::string> const& GetKeywords()
    {
        return _mailFilterKeywords;
    }

    bool HasKeyword(std::string const& normalized)
    {
        return std::find(_mailFilterKeywords.begin(), _mailFilterKeywords.end(), normalized) != _mailFilterKeywords.end();
    }

    void AddKeyword(std::string const& normalized)
    {
        std::string escaped = normalized;
        LoginDatabase.EscapeString(escaped);
        LoginDatabase.Execute("INSERT IGNORE INTO enhanced_support_mail_keywords (keyword) VALUES ('{}')", escaped);
        LoadKeywords();
    }

    void RemoveKeyword(std::string const& normalized)
    {
        std::string escaped = normalized;
        LoginDatabase.EscapeString(escaped);
        LoginDatabase.Execute("DELETE FROM enhanced_support_mail_keywords WHERE keyword = '{}'", escaped);
        LoadKeywords();
    }

    // Weak keywords live in the auth DB (enhanced_support_weak_keywords) and are
    // cached here (with their collapsed forms) so the chat hot path never hits the DB.
    void LoadWeakKeywords()
    {
        _weakKeywords.clear();
        _weakKeywordsCollapsed.clear();

        QueryResult result = LoginDatabase.Query("SELECT keyword FROM enhanced_support_weak_keywords");
        if (!result)
            return;

        do
        {
            std::string keyword = NormalizeKeyword(result->Fetch()[0].Get<std::string>());
            if (keyword.empty())
                continue;

            _weakKeywordsCollapsed.push_back(CollapseText(keyword));
            _weakKeywords.push_back(std::move(keyword));
        } while (result->NextRow());
    }

    std::vector<std::string> const& GetWeakKeywords()
    {
        return _weakKeywords;
    }

    bool HasWeakKeyword(std::string const& normalized)
    {
        return std::find(_weakKeywords.begin(), _weakKeywords.end(), normalized) != _weakKeywords.end();
    }

    void AddWeakKeyword(std::string const& normalized)
    {
        std::string escaped = normalized;
        LoginDatabase.EscapeString(escaped);
        LoginDatabase.Execute("INSERT IGNORE INTO enhanced_support_weak_keywords (keyword) VALUES ('{}')", escaped);
        LoadWeakKeywords();
    }

    void RemoveWeakKeyword(std::string const& normalized)
    {
        std::string escaped = normalized;
        LoginDatabase.EscapeString(escaped);
        LoginDatabase.Execute("DELETE FROM enhanced_support_weak_keywords WHERE keyword = '{}'", escaped);
        LoadWeakKeywords();
    }

    // Email patterns live in the auth DB (enhanced_support_email_patterns) and are
    // cached here so the character-create hook doesn't hit the DB for the list.
    void LoadEmailPatterns()
    {
        _emailPatterns.clear();

        QueryResult result = LoginDatabase.Query("SELECT pattern FROM enhanced_support_email_patterns");
        if (!result)
            return;

        do
        {
            std::string pattern = NormalizeKeyword(result->Fetch()[0].Get<std::string>());
            if (!pattern.empty())
                _emailPatterns.push_back(pattern);
        } while (result->NextRow());
    }

    std::vector<std::string> const& GetEmailPatterns()
    {
        return _emailPatterns;
    }

    bool GetEmailFilterEnabled()
    {
        return _emailFilterEnabled;
    }

    bool HasEmailPattern(std::string const& normalized)
    {
        return std::find(_emailPatterns.begin(), _emailPatterns.end(), normalized) != _emailPatterns.end();
    }

    void AddEmailPattern(std::string const& normalized)
    {
        std::string escaped = normalized;
        LoginDatabase.EscapeString(escaped);
        LoginDatabase.Execute("INSERT IGNORE INTO enhanced_support_email_patterns (pattern) VALUES ('{}')", escaped);
        LoadEmailPatterns();
    }

    void RemoveEmailPattern(std::string const& normalized)
    {
        std::string escaped = normalized;
        LoginDatabase.EscapeString(escaped);
        LoginDatabase.Execute("DELETE FROM enhanced_support_email_patterns WHERE pattern = '{}'", escaped);
        LoadEmailPatterns();
    }

    std::string const& GetBanAuthor()
    {
        return _mailFilterBanAuthor;
    }

    bool IsEnabled()
    {
        return _enabled;
    }

    uint8 GetMailFilterAction()
    {
        return _mailFilterAction;
    }

    uint8 GetMaxMailFilterAction()
    {
        return MAIL_FILTER_BAN_IP;
    }

    void SetMailFilterAction(uint8 action)
    {
        _mailFilterAction = action;
    }

    std::string_view GetFilterActionName(uint8 action)
    {
        switch (action)
        {
            case MAIL_FILTER_DISABLED:    return "disabled";
            case MAIL_FILTER_NOTIFY:      return "notify";
            case MAIL_FILTER_KICK:        return "kick";
            case MAIL_FILTER_BAN_ACCOUNT: return "ban account";
            case MAIL_FILTER_BAN_IP:      return "ban account + IP";
            default:                      return "unknown";
        }
    }

    std::string_view GetMailFilterActionName()
    {
        return GetFilterActionName(_mailFilterAction);
    }

    std::string const& GetMailFilterMessage()
    {
        return _mailFilterMessage;
    }

    bool GetMailSkipSameAccount()
    {
        return _mailSkipSameAccount;
    }

    uint8 GetChatFilterAction()
    {
        return _chatFilterAction;
    }

    std::string_view GetChatFilterActionName()
    {
        return GetFilterActionName(_chatFilterAction);
    }

    uint8 GetAggressiveMaxLevel()
    {
        return _aggressiveMaxLevel;
    }

    uint32 GetScoreThreshold()
    {
        return _scoreThreshold;
    }

    uint32 GetScoreKeywordPoints()
    {
        return _scoreKeywordPoints;
    }

    uint32 GetScoreMarkerPoints()
    {
        return _scoreMarkerPoints;
    }

    uint32 GetScoreDiscordInvitePoints()
    {
        return _scoreDiscordInvitePoints;
    }

    uint32 GetScoreWeakKeywordPoints()
    {
        return _scoreWeakPoints;
    }

    uint32 GetScoreWeakKeywordMaxPoints()
    {
        return _scoreWeakMaxPoints;
    }

    uint32 GetScoreRepeatCopyPoints()
    {
        return _scoreRepeatPoints;
    }

    uint32 GetScoreRepeatCopyMaxPoints()
    {
        return _scoreRepeatMaxPoints;
    }

    uint32 GetChatWindowSize()
    {
        return _chatWindowSize;
    }

    uint32 GetChatWindowSeconds()
    {
        return _chatWindowSeconds;
    }

    uint32 GetChatRepeatCount()
    {
        return _chatRepeatCount;
    }

    uint32 GetChatRepeatSeconds()
    {
        return _chatRepeatSeconds;
    }

    uint32 GetChatRepeatMinLength()
    {
        return _chatRepeatMinLength;
    }

    uint8 GetInviteFilterAction()
    {
        return _inviteFilterAction;
    }

    std::string_view GetInviteFilterActionName()
    {
        return GetFilterActionName(_inviteFilterAction);
    }

    uint8 GetInviteMaxLevel()
    {
        return _inviteMaxLevel;
    }

    uint32 GetInviteRateCount()
    {
        return _inviteRateCount;
    }

    uint32 GetInviteRateSeconds()
    {
        return _inviteRateSeconds;
    }

    uint32 GetGoldFilterThreshold()
    {
        return _goldFilterThresholdCopper;
    }

    uint32 GetLootFilterLevelGap()
    {
        return _lootFilterLevelGap;
    }

    uint32 GetLootFilterSources()
    {
        return _lootFilterSources;
    }

    uint8 GetLootFilterMaxLevel()
    {
        return _lootFilterMaxLevel;
    }

    uint32 GetLootBatchSeconds()
    {
        return _lootBatchSeconds;
    }

    int32 GetAuctionFilterMaxQuality()
    {
        return _auctionFilterMaxQuality;
    }

    uint32 GetAuctionFilterMinPrice()
    {
        return _auctionFilterMinPriceCopper;
    }

    bool GetAuctionFilterAlwaysLogGrey()
    {
        return _auctionFilterAlwaysLogGrey;
    }

    uint32 GetAuctionFilterGreyMinPrice()
    {
        return _auctionFilterGreyMinPriceCopper;
    }

    bool GetAuctionFilterOnListing()
    {
        return _auctionFilterOnListing;
    }

    uint32 GetAuctionFilterVendorMultiplier()
    {
        return _auctionFilterVendorMultiplier;
    }

    uint32 GetAuctionFilterVendorMinPrice()
    {
        return _auctionFilterVendorMinPriceCopper;
    }

    uint32 GetAuctionBatchSeconds()
    {
        return _auctionBatchSeconds;
    }

    std::string FormatMoney(uint32 copper)
    {
        return Acore::StringFormat("{}g {}s {}c", copper / GOLD, (copper % GOLD) / SILVER, copper % SILVER);
    }

    void LoadConfig()
    {
        _enabled = sConfigMgr->GetOption<bool>("EnhancedSupport.Enable", true);
        _mailFilterAction = sConfigMgr->GetOption<uint8>("EnhancedSupport.MailFilter.Action", MAIL_FILTER_DISABLED);
        _mailFilterMessage = sConfigMgr->GetOption<std::string>("EnhancedSupport.MailFilter.Message",
            "Your mail was blocked because it contains a prohibited keyword.");
        _mailFilterBanAuthor = sConfigMgr->GetOption<std::string>("EnhancedSupport.MailFilter.BanAuthor", "SupportModule");
        _mailSkipSameAccount = sConfigMgr->GetOption<bool>("EnhancedSupport.MailFilter.SkipSameAccount", false);

        _chatFilterAction = sConfigMgr->GetOption<uint8>("EnhancedSupport.ChatFilter.Action", MAIL_FILTER_DISABLED);
        _chatFilterMessage = sConfigMgr->GetOption<std::string>("EnhancedSupport.ChatFilter.Message",
            "Your message was blocked because it contains a prohibited keyword.");
        _aggressiveMaxLevel = sConfigMgr->GetOption<uint8>("EnhancedSupport.AggressiveMaxLevel", 0);

        _scoreThreshold = sConfigMgr->GetOption<uint32>("EnhancedSupport.Score.Threshold", 4);
        _scoreKeywordPoints = sConfigMgr->GetOption<uint32>("EnhancedSupport.Score.KeywordPoints", 2);
        _scoreMarkerPoints = sConfigMgr->GetOption<uint32>("EnhancedSupport.Score.MarkerPoints", 2);
        _scoreDiscordInvitePoints = sConfigMgr->GetOption<uint32>("EnhancedSupport.Score.DiscordInvitePoints", 1);
        _scoreWeakPoints = sConfigMgr->GetOption<uint32>("EnhancedSupport.Score.WeakKeywordPoints", 1);
        _scoreWeakMaxPoints = sConfigMgr->GetOption<uint32>("EnhancedSupport.Score.WeakKeywordMaxPoints", 2);
        _scoreRepeatPoints = sConfigMgr->GetOption<uint32>("EnhancedSupport.Score.RepeatCopyPoints", 1);
        _scoreRepeatMaxPoints = sConfigMgr->GetOption<uint32>("EnhancedSupport.Score.RepeatCopyMaxPoints", 2);

        if (_scoreThreshold != 0 && _scoreKeywordPoints >= _scoreThreshold)
            LOG_WARN("module.enhancedsupport",
                "Score: KeywordPoints ({}) >= Threshold ({}) - a collapsed keyword hit alone will act on low-level senders. "
                "Despaced normal phrases can fuse into keywords, so expect false positives.",
                _scoreKeywordPoints, _scoreThreshold);

        _chatWindowSize = sConfigMgr->GetOption<uint32>("EnhancedSupport.ChatFilter.WindowSize", 0);
        _chatWindowSeconds = sConfigMgr->GetOption<uint32>("EnhancedSupport.ChatFilter.WindowSeconds", 0);

        _chatRepeatCount = sConfigMgr->GetOption<uint32>("EnhancedSupport.ChatFilter.RepeatCount", 0);
        _chatRepeatSeconds = sConfigMgr->GetOption<uint32>("EnhancedSupport.ChatFilter.RepeatSeconds", 0);
        _chatRepeatMinLength = sConfigMgr->GetOption<uint32>("EnhancedSupport.ChatFilter.RepeatMinLength", 10);

        _inviteFilterAction = sConfigMgr->GetOption<uint8>("EnhancedSupport.InviteFilter.Action", MAIL_FILTER_DISABLED);
        _inviteFilterMessage = sConfigMgr->GetOption<std::string>("EnhancedSupport.InviteFilter.Message",
            "Your party invite was blocked.");
        _inviteMaxLevel = sConfigMgr->GetOption<uint8>("EnhancedSupport.InviteFilter.MaxLevel", 0);
        _inviteRateCount = sConfigMgr->GetOption<uint32>("EnhancedSupport.InviteFilter.RateCount", 0);
        _inviteRateSeconds = sConfigMgr->GetOption<uint32>("EnhancedSupport.InviteFilter.RateSeconds", 0);

        // Accepts a g/s/c money string ("100g", "50g 30s") like the .send money
        // command; a bare number is copper. 0 (or unparseable) disables the check.
        std::string const goldThreshold = ToLowerAscii(sConfigMgr->GetOption<std::string>("EnhancedSupport.GoldFilter.Threshold", "0"));
        Optional<int32> const parsed = goldThreshold.find_first_of("gsc") != std::string::npos
            ? MoneyStringToMoney(goldThreshold)
            : Acore::StringTo<int32>(goldThreshold);
        if (!parsed)
        {
            LOG_WARN("module.enhancedsupport",
                "GoldFilter: could not parse EnhancedSupport.GoldFilter.Threshold = \"{}\"; gold check disabled.", goldThreshold);
            _goldFilterThresholdCopper = 0;
        }
        else
            _goldFilterThresholdCopper = *parsed > 0 ? static_cast<uint32>(*parsed) : 0;

        _lootFilterLevelGap = sConfigMgr->GetOption<uint32>("EnhancedSupport.LootFilter.LevelGap", 0);
        _lootFilterSources = sConfigMgr->GetOption<uint32>("EnhancedSupport.LootFilter.Sources", 0);
        _lootFilterMaxLevel = sConfigMgr->GetOption<uint8>("EnhancedSupport.LootFilter.MaxLevel", 0);
        _lootBatchSeconds = sConfigMgr->GetOption<uint32>("EnhancedSupport.LootFilter.BatchSeconds", 0);

        _auctionFilterMaxQuality = sConfigMgr->GetOption<int32>("EnhancedSupport.AuctionFilter.MaxQuality", -1);
        _auctionFilterAlwaysLogGrey = sConfigMgr->GetOption<bool>("EnhancedSupport.AuctionFilter.AlwaysLogGrey", false);
        _auctionFilterOnListing = sConfigMgr->GetOption<bool>("EnhancedSupport.AuctionFilter.OnListing", false);
        _auctionFilterMinPriceCopper = ParseMoneyOption("EnhancedSupport.AuctionFilter.MinPrice");
        _auctionFilterGreyMinPriceCopper = ParseMoneyOption("EnhancedSupport.AuctionFilter.GreyMinPrice");
        _auctionFilterVendorMultiplier = sConfigMgr->GetOption<uint32>("EnhancedSupport.AuctionFilter.VendorMultiplier", 0);
        _auctionFilterVendorMinPriceCopper = ParseMoneyOption("EnhancedSupport.AuctionFilter.VendorMinPrice");
        _vendorGoldItemsBuilt = false;

        _emailFilterEnabled = sConfigMgr->GetOption<bool>("EnhancedSupport.EmailFilter.Enable", true);
        _auctionBatchSeconds = sConfigMgr->GetOption<uint32>("EnhancedSupport.AuctionFilter.BatchSeconds", 0);

        _startupNoticeEnabled = sConfigMgr->GetOption<bool>("EnhancedSupport.StartupNotice.Enable", false);
        _startupNoticeMessage = sConfigMgr->GetOption<std::string>("EnhancedSupport.StartupNotice.Message", "Server restarted!");
        _startupNoticeDelaySeconds = sConfigMgr->GetOption<uint32>("EnhancedSupport.StartupNotice.DelaySeconds", 5);

        LoadArenaTelemetryConfig();
        LoadDormantLoginConfig();
        LoadWardenAlertConfig();
    }
}

// Reads config once on startup and on .reload config, so hot paths can read the
// cached value instead of calling sConfigMgr each time. Keywords are loaded from
// the DB on startup (config load runs before the DB is ready).
class EnhancedSupportWorldScript : public WorldScript
{
public:
    EnhancedSupportWorldScript() : WorldScript("EnhancedSupportWorldScript", {
        WORLDHOOK_ON_AFTER_CONFIG_LOAD,
        WORLDHOOK_ON_STARTUP,
        WORLDHOOK_ON_UPDATE
    }) { }

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        EnhancedSupport::LoadConfig();
    }

    void OnStartup() override
    {
        EnhancedSupport::LoadKeywords();
        EnhancedSupport::LoadWeakKeywords();
        EnhancedSupport::LoadEmailPatterns();

        if (!_enabled || !_startupNoticeEnabled)
            return;

        // The Discord relay (mod-chat-transmitter) connects its WebSocket on a
        // background thread during startup, so sending here directly is racy.
        // Defer a few seconds: by then the relay's client exists and its own
        // queue buffers the request until the handshake completes.
        _scheduler.Schedule(std::chrono::seconds(_startupNoticeDelaySeconds), [](TaskContext /*context*/)
        {
            SendStartupNotice();
        });
    }

    void OnUpdate(uint32 diff) override
    {
        _scheduler.Update(diff);

#ifdef HAS_CHAT_TRANSMITTER
        time_t const now = GameTime::GetGameTime().count();
        if (!_lootBatches.empty())
            FlushDueLootBatches(now);
        if (!_auctionBatches.empty())
            FlushDueAuctionBatches(now);
#endif
    }

private:
    static void SendStartupNotice()
    {
        // Re-check: an admin may have disabled it via .reload config during the delay.
        if (!_enabled || !_startupNoticeEnabled)
            return;

#ifdef HAS_CHAT_TRANSMITTER
        std::string note = Acore::StringFormat(
            "🔄 **{}**\n```\n{}\n```{}\n👥 Peak players: {}",
            _startupNoticeMessage, GitRevision::GetFullVersion(),
            FormatPreviousSession(), FormatPeakPlayers());
        sChatTransmitter->QueueNotification("ServerStatus", note);
        LOG_INFO("module.enhancedsupport", "StartupNotice: queued Discord server-start notice (revision {})", GitRevision::GetHash());
#else
        LOG_WARN("module.enhancedsupport", "StartupNotice is enabled but mod-chat-transmitter is not available; no Discord notice will be sent.");
#endif
    }

    // How the previous session ended and why, mirroring ".server info". Empty
    // when there is no previous `uptime` row (first start on this realm).
    static std::string FormatPreviousSession()
    {
        Optional<PreviousSessionInfo> const& previous = sWorld->GetPreviousSessionInfo();
        if (!previous)
            return {};

        std::string uptime = secsToTimeString(previous->Uptime.count());
        std::string outcome;
        if (previous->Crashed)
        {
            std::string lastSeen = Acore::Time::TimeToTimestampStr(previous->StartTime + previous->Uptime);
            // A crash with a type set happened after the world loop had already stopped
            if (previous->Type == SHUTDOWN_TYPE_UNKNOWN)
                outcome = Acore::StringFormat("💥 Previous session crashed after {} (last online {})", uptime, lastSeen);
            else
                outcome = Acore::StringFormat("💥 Previous session crashed during {} after {} (last online {})",
                    ShutdownTypeName(previous->Type), uptime, lastSeen);
        }
        else if (previous->Type == SHUTDOWN_TYPE_UNKNOWN)
            outcome = Acore::StringFormat("⏱️ Previous session ran for {}", uptime);
        else
            outcome = Acore::StringFormat("⏱️ Previous session ended by {} after {}", ShutdownTypeName(previous->Type), uptime);

        if (!previous->Reason.empty())
            outcome += Acore::StringFormat("\n📝 Reason: {}", previous->Reason);

        return "\n" + outcome;
    }

    // After a crash the previous session's peak is only as fresh as the core's
    // last periodic `uptime` write (worldserver UpdateUptimeInterval).
    static std::string FormatPeakPlayers()
    {
        uint32 const lifetimePeak = sWorld->GetLifetimeMaxPlayerCount();

        Optional<PreviousSessionInfo> const& previous = sWorld->GetPreviousSessionInfo();
        if (!previous)
            return Acore::StringFormat("{} all time", lifetimePeak);

        QueryResult result = LoginDatabase.Query(
            "SELECT maxplayers FROM uptime WHERE realmid = {} AND starttime = {}",
            realm.Id.Realm, previous->StartTime.count());
        if (!result)
            return Acore::StringFormat("{} all time", lifetimePeak);

        return Acore::StringFormat("{} last session, {} all time", result->Fetch()[0].Get<uint16>(), lifetimePeak);
    }

    static std::string_view ShutdownTypeName(SessionShutdownType type)
    {
        switch (type)
        {
            case SHUTDOWN_TYPE_RESTART:
                return "restart";
            case SHUTDOWN_TYPE_ERROR:
                return "error";
            default:
                return "shutdown";
        }
    }

    TaskScheduler _scheduler;
};

// Blocks player-sent mail whose subject/body match a configured keyword, and
// logs (without blocking) mail carrying gold above the configured threshold.
class EnhancedSupportMailFilter : public PlayerScript
{
public:
    EnhancedSupportMailFilter() : PlayerScript("EnhancedSupportMailFilter", {
        PLAYERHOOK_CAN_SEND_MAIL
    }) { }

    bool OnPlayerCanSendMail(Player* player, ObjectGuid receiverGuid, ObjectGuid /*mailbox*/,
        std::string& subject, std::string& body, uint32 money, uint32 /*COD*/, Item* /*item*/) override
    {
        if (!_enabled)
            return true;

        // Sending to your own alt (same account) is never advertising or gold
        // selling, so skip both the keyword and high-value checks when enabled.
        if (_mailSkipSameAccount && IsSameAccountTransfer(player, receiverGuid))
            return true;

        // Log-only: flag unusually large gold transfers without blocking them.
        LogHighValueMail(player, receiverGuid, money, subject);

        if (_mailFilterAction == MAIL_FILTER_DISABLED || _mailFilterKeywords.empty())
            return true;

        std::string const text = subject + '\n' + body;
        std::string matched = FindMatchingKeyword(text);
        char const* layer = "strict";

        // Scored collapsed match for low-level senders (see helper). Mail has
        // no repetition history, so only keyword/marker/weak signals apply.
        if (matched.empty())
        {
            matched = FindScoredMatch(player, text);
            if (!matched.empty())
                layer = "score";
        }

        if (matched.empty())
            return true;

        std::string const receiverName = ResolveCharacterName(receiverGuid);

        LOG_INFO("module.enhancedsupport",
            "MailFilter: blocked mail from {} ({}, level {}) to {} ({}) - matched keyword '{}', layer {}, action {} | subject: \"{}\" | body: \"{}\"",
            player->GetName(), player->GetGUID().GetCounter(), static_cast<uint32>(player->GetLevel()),
            receiverName, receiverGuid.GetCounter(), matched,
            layer, static_cast<uint32>(_mailFilterAction), subject, body);

#ifdef HAS_CHAT_TRANSMITTER
        {
            std::string note = Acore::StringFormat(
                "🚫 **Mail blocked** — keyword `{}`, {} layer, action `{}`\n"
                "👤 From: **{}** (GUID {}, level {}) | Account {} | IP {}\n"
                "📬 To: **{}** (GUID {})\n"
                "✉️ Subject: {}\n"
                "📝 Body: {}",
                matched, layer, EnhancedSupport::GetMailFilterActionName(),
                player->GetName(), player->GetGUID().GetCounter(), static_cast<uint32>(player->GetLevel()),
                player->GetSession()->GetAccountId(), player->GetSession()->GetRemoteAddress(),
                receiverName, receiverGuid.GetCounter(),
                subject, body);
            sChatTransmitter->QueueNotification("MailFilter", note);
        }
#endif

        ApplyFilterAction(player, _mailFilterAction, _mailFilterMessage,
            "EnhancedSupport: prohibited mail content", MAIL_FILTER_BAN_REASON);

        return false;
    }

private:
    static std::string ResolveCharacterName(ObjectGuid guid)
    {
        std::string name;
        if (!sCharacterCache->GetCharacterNameByGuid(guid, name) || name.empty())
            name = "Unknown";
        return name;
    }

    // True if the receiver character belongs to the sender's account.
    static bool IsSameAccountTransfer(Player* sender, ObjectGuid receiverGuid)
    {
        uint32 const receiverAccountId = sCharacterCache->GetCharacterAccountIdByGuid(receiverGuid);
        return receiverAccountId != 0 && receiverAccountId == sender->GetSession()->GetAccountId();
    }

    static void LogHighValueMail(Player* player, ObjectGuid receiverGuid, uint32 money, std::string const& subject)
    {
        if (_goldFilterThresholdCopper == 0 || money < _goldFilterThresholdCopper)
            return;

        // The core fires the CanSendMail hook once per attached item, so a single
        // mail with N attachments would log N times. Collapse repeated calls for
        // the same mail; mail handling runs on the world thread, so no locking.
        static ObjectGuid lastSender;
        static ObjectGuid lastReceiver;
        static uint32 lastMoney = 0;
        static Milliseconds lastTime = 0ms;

        Milliseconds const now = GameTime::GetGameTimeMS();
        if (player->GetGUID() == lastSender && receiverGuid == lastReceiver
            && money == lastMoney && now - lastTime < 1s)
            return;

        lastSender = player->GetGUID();
        lastReceiver = receiverGuid;
        lastMoney = money;
        lastTime = now;

        std::string const amount = EnhancedSupport::FormatMoney(money);
        std::string const threshold = EnhancedSupport::FormatMoney(_goldFilterThresholdCopper);
        std::string const receiverName = ResolveCharacterName(receiverGuid);

        LOG_INFO("module.enhancedsupport",
            "MailFilter: high-value mail from {} ({}) to {} ({}) - {} (threshold {}) | Account {} | IP {} | subject: \"{}\"",
            player->GetName(), player->GetGUID().GetCounter(),
            receiverName, receiverGuid.GetCounter(),
            amount, threshold,
            player->GetSession()->GetAccountId(), player->GetSession()->GetRemoteAddress(), subject);

#ifdef HAS_CHAT_TRANSMITTER
        std::string note = Acore::StringFormat(
            "💰 **High-value mail** — {} (threshold {})\n"
            "👤 From: **{}** (GUID {}) | Account {} | IP {}\n"
            "📬 To: **{}** (GUID {})\n"
            "✉️ Subject: {}",
            amount, threshold,
            player->GetName(), player->GetGUID().GetCounter(),
            player->GetSession()->GetAccountId(), player->GetSession()->GetRemoteAddress(),
            receiverName, receiverGuid.GetCounter(), subject);
        sChatTransmitter->QueueNotification("MailFilter", note);
#endif
    }
};

// Filters player chat against the same keyword list as the mail filter. SAY/YELL/
// EMOTE arrive via OnPlayerBeforeSendChatMessage, which can't abort the broadcast,
// so a matched message is blanked. Party, whisper and channel chat arrive via the
// boolean OnPlayerCanUseChat overloads, which abort the broadcast when we return false.
class EnhancedSupportChatFilter : public PlayerScript
{
public:
    EnhancedSupportChatFilter() : PlayerScript("EnhancedSupportChatFilter", {
        PLAYERHOOK_ON_BEFORE_SEND_CHAT_MESSAGE,
        PLAYERHOOK_CAN_PLAYER_USE_GROUP_CHAT,
        PLAYERHOOK_CAN_PLAYER_USE_PRIVATE_CHAT,
        PLAYERHOOK_CAN_PLAYER_USE_CHANNEL_CHAT,
        PLAYERHOOK_ON_LOGOUT
    }) { }

    void OnPlayerBeforeSendChatMessage(Player* player, uint32& type, uint32& lang, std::string& msg) override
    {
        if (!FilterEnabled() || lang == LANG_ADDON || (type != CHAT_MSG_SAY && type != CHAT_MSG_YELL && type != CHAT_MSG_EMOTE))
            return;

        // This hook runs before the message is broadcast but can't stop it, so
        // clear the text to keep the prohibited content from reaching others.
        if (FilterMessage(player, type, msg))
            msg.clear();
    }

    bool OnPlayerCanUseChat(Player* player, uint32 type, uint32 lang, std::string& msg, Group* /*group*/) override
    {
        if (!FilterEnabled() || lang == LANG_ADDON || (type != CHAT_MSG_PARTY && type != CHAT_MSG_PARTY_LEADER))
            return true;

        // Returning false aborts the broadcast, so no need to blank the text.
        return !FilterMessage(player, type, msg);
    }

    bool OnPlayerCanUseChat(Player* player, uint32 type, uint32 lang, std::string& msg, Player* /*receiver*/) override
    {
        if (!FilterEnabled() || lang == LANG_ADDON || type != CHAT_MSG_WHISPER)
            return true;

        // Returning false aborts the broadcast, so no need to blank the text.
        return !FilterMessage(player, type, msg);
    }

    bool OnPlayerCanUseChat(Player* player, uint32 type, uint32 lang, std::string& msg, Channel* /*channel*/) override
    {
        if (!FilterEnabled() || lang == LANG_ADDON || type != CHAT_MSG_CHANNEL)
            return true;

        // Returning false aborts the broadcast, so no need to blank the text.
        return !FilterMessage(player, type, msg);
    }

    void OnPlayerLogout(Player* player) override
    {
        ClearChatWindow(player->GetGUID());
        ClearRepeatWindow(player->GetGUID());
    }

private:
    static bool FilterEnabled()
    {
        // The repetition pass needs no keywords, so an empty keyword list only
        // disables the filter when that pass is off too.
        return _enabled && _chatFilterAction != MAIL_FILTER_DISABLED
            && (!_mailFilterKeywords.empty() || RepeatFilterConfigured());
    }

    // Runs both match layers over a chat message; on a hit it logs, relays to
    // Discord and applies the configured action. Returns true if the message
    // matched and must be suppressed by the caller.
    static bool FilterMessage(Player* player, uint32 type, std::string const& msg)
    {
        // Layer 1: strict contiguous match, applies to every sender.
        std::string matched = FindMatchingKeyword(msg);
        char const* layer = "strict";

        // Record the message for the repetition signal up front: the copy count
        // feeds the scored pass and the standalone repeat verdict (layer 4).
        uint32 const repeatCopies = RecordRepeatAndCount(player, msg);

        // Layer 2: scored collapsed match for low-level senders (see helper).
        if (matched.empty())
        {
            matched = FindScoredMatch(player, msg, repeatCopies);
            if (!matched.empty())
                layer = "score";
        }

        // Layer 3: windowed match across the sender's recent lines (see helper),
        // for ads split over several messages.
        if (matched.empty())
        {
            matched = FindWindowedMatch(player, msg);
            if (!matched.empty())
                layer = "windowed";
        }

        // Layer 4: keyword-independent repetition verdict, for ads no keyword
        // covers yet (see the _chatRepeatCount comment).
        if (matched.empty() && repeatCopies != 0 && repeatCopies >= _chatRepeatCount)
        {
            matched = Acore::StringFormat("same message x{} within {}s", repeatCopies, _chatRepeatSeconds);
            layer = "repeat";
        }

        if (matched.empty())
            return false;

        // A match means the buffered lines have been acted on; drop the history
        // so the same window doesn't re-fire on the sender's next message.
        ClearChatWindow(player->GetGUID());
        ClearRepeatWindow(player->GetGUID());

        LOG_INFO("module.enhancedsupport",
            "ChatFilter: blocked {} from {} ({}, level {}) - matched keyword '{}', layer {}, action {} | message: \"{}\"",
            ChatTypeName(type), player->GetName(), player->GetGUID().GetCounter(),
            static_cast<uint32>(player->GetLevel()), matched,
            layer, static_cast<uint32>(_chatFilterAction), msg);

#ifdef HAS_CHAT_TRANSMITTER
        {
            std::string note = Acore::StringFormat(
                "🚫 **Chat blocked** — keyword `{}`, {} layer, action `{}`\n"
                "👤 From: **{}** (GUID {}, level {}) | Account {} | IP {}\n"
                "💬 Channel: {}\n"
                "📝 Message: {}",
                matched, layer, EnhancedSupport::GetChatFilterActionName(),
                player->GetName(), player->GetGUID().GetCounter(), static_cast<uint32>(player->GetLevel()),
                player->GetSession()->GetAccountId(), player->GetSession()->GetRemoteAddress(),
                ChatTypeName(type), msg);
            sChatTransmitter->QueueNotification("ChatFilter", note);
        }
#endif

        ApplyFilterAction(player, _chatFilterAction, _chatFilterMessage,
            "EnhancedSupport: prohibited chat content", CHAT_FILTER_BAN_REASON);

        return true;
    }

    static char const* ChatTypeName(uint32 type)
    {
        switch (type)
        {
            case CHAT_MSG_SAY:          return "say";
            case CHAT_MSG_YELL:         return "yell";
            case CHAT_MSG_EMOTE:        return "emote";
            case CHAT_MSG_WHISPER:      return "whisper";
            case CHAT_MSG_PARTY:        return "party";
            case CHAT_MSG_PARTY_LEADER: return "party leader";
            case CHAT_MSG_CHANNEL:      return "channel";
            default:                    return "chat";
        }
    }
};

// Logs (without blocking) when a character loots an item whose required level
// sits far above their own - e.g. a level-5 character pulling high-level gear
// from a world chest. Log-only; intended to surface boosting or exploits.
class EnhancedSupportLootFilter : public PlayerScript
{
public:
    EnhancedSupportLootFilter() : PlayerScript("EnhancedSupportLootFilter", {
        PLAYERHOOK_ON_LOOT_ITEM,
        PLAYERHOOK_ON_LOGOUT
    }) { }

    void OnPlayerLootItem(Player* player, Item* item, uint32 count, ObjectGuid lootguid) override
    {
        if (!_enabled || _lootFilterLevelGap == 0 || !item)
            return;

        ItemTemplate const* proto = item->GetTemplate();
        if (!proto || proto->RequiredLevel == 0)
            return;

        uint32 const playerLevel = player->GetLevel();
        if (_lootFilterMaxLevel != 0 && playerLevel > _lootFilterMaxLevel)
            return;

        if (proto->RequiredLevel <= playerLevel)
            return;

        uint32 const gap = proto->RequiredLevel - playerLevel;
        if (gap < _lootFilterLevelGap)
            return;

        LootSource const src = ResolveLootSource(player, lootguid);

        // Fish are caught well above the looter's level by design, so skip loot
        // pulled from a fishing bobber or fishing hole.
        if (src.isFishing)
            return;

        // Restrict to the configured loot sources (0 = watch every source).
        if (_lootFilterSources != 0 && !(src.typeFlag & _lootFilterSources))
            return;

        std::string const location = ResolveLocation(player);
        bool const inGroup = player->GetGroup() != nullptr;

        LOG_INFO("module.enhancedsupport",
            "LootFilter: {} ({}, level {}) looted {}x [{}] ({}, requires level {}, gap {}) from {} {} (entry {}, spawn {}) at {} | {} | Account {} | IP {}",
            player->GetName(), player->GetGUID().GetCounter(), playerLevel,
            count, proto->Name1, proto->ItemId, proto->RequiredLevel, gap,
            src.label, src.name, src.entry, src.spawnId, location,
            inGroup ? "in group" : "not in group",
            player->GetSession()->GetAccountId(), player->GetSession()->GetRemoteAddress());

#ifdef HAS_CHAT_TRANSMITTER
        std::string sourceLine = Acore::StringFormat("{} | 🗺️ {}", FormatDiscordSource(src), location);

        // No world spawn to go to (container in bags, corpse, player, despawned
        // source); give the GM a ready-to-paste teleport to the looter instead.
        if (!src.spawnId)
            sourceLine += Acore::StringFormat(
                "\n🧭 Looter at: `.go xyz {:.3f} {:.3f} {:.3f} {} {:.3f}`",
                player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(),
                player->GetMapId(), player->GetOrientation());

        std::string header = Acore::StringFormat(
            "👤 **{}** (GUID {}) | Account {} | IP {} | {}",
            player->GetName(), player->GetGUID().GetCounter(),
            player->GetSession()->GetAccountId(), player->GetSession()->GetRemoteAddress(),
            inGroup ? "👥 in group" : "🧍 solo");

        QueueOrBatchLoot(player->GetGUID(), lootguid, std::move(header), std::move(sourceLine),
            playerLevel, LootBatchItem{ proto->Name1, proto->ItemId, count, proto->RequiredLevel, gap });
#endif
    }

    void OnPlayerLogout(Player* player) override
    {
#ifdef HAS_CHAT_TRANSMITTER
        // Send any pending batch before the looter's data goes stale.
        FlushLooterLoot(player->GetGUID());
#endif
    }

private:
    struct LootSource
    {
        char const* label = "unknown source";
        std::string name;                // creature/object/container name; empty if unresolved
        uint32 entry = 0;                // template entry (item id for a container); 0 if unresolved
        ObjectGuid::LowType spawnId = 0; // DB spawn id; 0 for items and temporary objects
        uint32 typeFlag = 0;             // matching LootSourceFlag; 0 for an unrecognised source
        bool isCreature = false;
        bool isGameObject = false;
        bool isItem = false;             // a container item in the looter's bags
        bool isFishing = false;
    };

    // Resolves the live loot source on the player's map to recover its template
    // entry and DB spawn id - the loot GUID itself is a transient runtime GUID,
    // not the stable spawn id.
    static LootSource ResolveLootSource(Player* player, ObjectGuid lootguid)
    {
        LootSource src;
        Map* map = player->GetMap();

        if (lootguid.IsGameObject())
        {
            src.isGameObject = true;
            src.typeFlag = LOOT_SOURCE_GAMEOBJECT;
            src.label = "object/chest";
            if (GameObject* go = map->GetGameObject(lootguid))
            {
                src.entry = go->GetEntry();
                src.spawnId = go->GetSpawnId();
                src.name = go->GetName();
                GameobjectTypes const type = go->GetGoType();
                src.isFishing = type == GAMEOBJECT_TYPE_FISHINGNODE || type == GAMEOBJECT_TYPE_FISHINGHOLE;
            }
        }
        else if (lootguid.IsCreature())
        {
            src.isCreature = true;
            src.typeFlag = LOOT_SOURCE_CREATURE;
            src.label = "creature";
            if (Creature* creature = map->GetCreature(lootguid))
            {
                src.entry = creature->GetEntry();
                src.spawnId = creature->GetSpawnId();
                src.name = creature->GetName();
            }
        }
        else if (lootguid.IsItem())
        {
            src.isItem = true;
            src.typeFlag = LOOT_SOURCE_CONTAINER;
            src.label = "container";
            // A container is an item in the looter's own bags, not a world object.
            if (Item* container = player->GetItemByGuid(lootguid))
            {
                src.entry = container->GetEntry();
                if (ItemTemplate const* containerProto = container->GetTemplate())
                    src.name = containerProto->Name1;
            }
        }
        else if (lootguid.IsCorpse())
        {
            src.typeFlag = LOOT_SOURCE_CORPSE;
            src.label = "corpse";
        }
        else if (lootguid.IsPlayer())
        {
            src.typeFlag = LOOT_SOURCE_PLAYER;
            src.label = "player";
        }

        return src;
    }

    // "Zone - Subarea" for the looter's position, resolved the same way as the
    // .pinfo command: the area's parent zone is the broad zone, the area itself
    // the subarea (omitted when the player is directly in a top-level zone).
    static std::string ResolveLocation(Player* player)
    {
        LocaleConstant const locale = player->GetSession()->GetSessionDbcLocale();

        AreaTableEntry const* area = sAreaTableStore.LookupEntry(player->GetAreaId());
        if (!area)
            return "unknown";

        std::string zoneName = area->area_name[locale];
        if (AreaTableEntry const* zone = sAreaTableStore.LookupEntry(area->zone))
            return Acore::StringFormat("{} - {}", zone->area_name[locale], zoneName);

        return zoneName;
    }

#ifdef HAS_CHAT_TRANSMITTER
    // Discord "Source" line, linking creatures/objects/containers to their aowow
    // page by template entry. Other sources (corpses, players) carry no link.
    static std::string FormatDiscordSource(LootSource const& src)
    {
        if (src.isCreature && src.entry)
            return Acore::StringFormat(
                "{} [{} #{}](https://wowgaming.altervista.org/aowow/?npc={}) (spawn {})",
                src.label, src.name, src.entry, src.entry, src.spawnId);

        if (src.isGameObject && src.entry)
            return Acore::StringFormat(
                "{} [{} #{}](https://wowgaming.altervista.org/aowow/?object={}) (spawn {})",
                src.label, src.name, src.entry, src.entry, src.spawnId);

        if (src.isItem && src.entry)
            return Acore::StringFormat(
                "{} [{} #{}](https://wowgaming.altervista.org/aowow/?item={})",
                src.label, src.name, src.entry, src.entry);

        return std::string(src.label);
    }
#endif
};

// Blocks a sender's group invites once they fire too many in a short window - the
// pattern of throwaway low-level characters mass-inviting players to spam. The
// core's invite handler drops the invite silently when this hook returns false.
class EnhancedSupportInviteFilter : public PlayerScript
{
public:
    EnhancedSupportInviteFilter() : PlayerScript("EnhancedSupportInviteFilter", {
        PLAYERHOOK_CAN_GROUP_INVITE,
        PLAYERHOOK_ON_LOGOUT
    }) { }

    bool OnPlayerCanGroupInvite(Player* player, std::string& membername) override
    {
        if (!_enabled || _inviteFilterAction == MAIL_FILTER_DISABLED || _inviteRateCount == 0 || _inviteRateSeconds == 0)
            return true;

        // Only watch low-level inviters (gold-seller bots are throwaway low-level
        // characters); 0 means watch every level.
        if (_inviteMaxLevel != 0 && player->GetLevel() > _inviteMaxLevel)
            return true;

        // Don't count invites to a guildmate, to someone who has the inviter
        // friended, or to someone on the same IP (same household / multiboxer) -
        // those are legitimate, not spam.
        if (Player* invitee = ObjectAccessor::FindPlayerByName(membername, false))
        {
            uint32 const guildId = player->GetGuildId();
            if (guildId != 0 && invitee->GetGuildId() == guildId)
                return true;

            PlayerSocial* social = invitee->GetSocial();
            if (social && social->HasFriend(player->GetGUID()))
                return true;

            if (invitee->GetSession() && invitee->GetSession()->GetRemoteAddress() == player->GetSession()->GetRemoteAddress())
                return true;
        }

        uint32 const count = RecordInviteAndCount(player->GetGUID());
        if (count <= _inviteRateCount)
            return true;

        LOG_INFO("module.enhancedsupport",
            "InviteFilter: blocked group invite from {} ({}, level {}) to {} - {} invites in {}s (limit {}), action {} | Account {} | IP {}",
            player->GetName(), player->GetGUID().GetCounter(), static_cast<uint32>(player->GetLevel()),
            membername, count, _inviteRateSeconds, _inviteRateCount, static_cast<uint32>(_inviteFilterAction),
            player->GetSession()->GetAccountId(), player->GetSession()->GetRemoteAddress());

#ifdef HAS_CHAT_TRANSMITTER
        {
            std::string note = Acore::StringFormat(
                "🚫 **Invite spam blocked** — {} invites in {}s (limit {}), action `{}`\n"
                "👤 From: **{}** (GUID {}, level {}) | Account {} | IP {}\n"
                "📨 Target: {}",
                count, _inviteRateSeconds, _inviteRateCount, EnhancedSupport::GetInviteFilterActionName(),
                player->GetName(), player->GetGUID().GetCounter(), static_cast<uint32>(player->GetLevel()),
                player->GetSession()->GetAccountId(), player->GetSession()->GetRemoteAddress(),
                membername);
            sChatTransmitter->QueueNotification("ChatFilter", note);
        }
#endif

        ApplyFilterAction(player, _inviteFilterAction, _inviteFilterMessage,
            "EnhancedSupport: party invite spam", INVITE_FILTER_BAN_REASON);

        return false;
    }

    void OnPlayerLogout(Player* player) override
    {
        ClearInviteWindow(player->GetGUID());
    }
};

// Logs (without blocking) auctions of low-quality items put up for an unreasonable
// price - a way to move value between characters dressed up as a normal sale. Flags
// completed sales (where both parties and the paid price are known) and, optionally,
// the listings themselves.
class EnhancedSupportAuctionFilter : public AuctionHouseScript
{
public:
    EnhancedSupportAuctionFilter() : AuctionHouseScript("EnhancedSupportAuctionFilter", {
        AUCTIONHOUSEHOOK_ON_AUCTION_ADD,
        AUCTIONHOUSEHOOK_ON_AUCTION_SUCCESSFUL
    }) { }

    void OnAuctionAdd(AuctionHouseObject* /*ah*/, AuctionEntry* entry) override
    {
        if (!_enabled || !_auctionFilterOnListing || !AuctionFilterActive() || !entry)
            return;

        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(entry->item_template);

        // Asking price is the buyout when set, otherwise the starting bid.
        uint32 const price = entry->buyout ? entry->buyout : entry->startbid;
        if (!IsSuspiciousAuction(proto, entry->itemCount, price))
            return;

        Report("listing", proto, entry->item_template, entry->itemCount, price, entry->owner, ObjectGuid::Empty);
    }

    void OnAuctionSuccessful(AuctionHouseObject* /*ah*/, AuctionEntry* entry) override
    {
        if (!_enabled || !AuctionFilterActive() || !entry)
            return;

        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(entry->item_template);

        // On a completed sale (buyout or won bid) entry->bid holds the price paid.
        if (!IsSuspiciousAuction(proto, entry->itemCount, entry->bid))
            return;

        Report("sale", proto, entry->item_template, entry->itemCount, entry->bid, entry->owner, entry->bidder);
    }

private:
    struct PartyInfo
    {
        std::string name;
        uint32 account = 0;
        std::string ip;  // resolvable only while the character is online
    };

    static PartyInfo ResolveParty(ObjectGuid guid)
    {
        PartyInfo info;
        if (!sCharacterCache->GetCharacterNameByGuid(guid, info.name) || info.name.empty())
            info.name = "Unknown";

        info.account = sCharacterCache->GetCharacterAccountIdByGuid(guid);

        if (Player* player = ObjectAccessor::FindPlayer(guid))
            info.ip = player->GetSession()->GetRemoteAddress();
        else
            info.ip = "offline";

        return info;
    }

    static void Report(char const* event, ItemTemplate const* proto, uint32 itemId, uint32 count,
        uint32 price, ObjectGuid seller, ObjectGuid buyer)
    {
        std::string const itemName = proto ? proto->Name1 : "Unknown";
        uint32 const quality = proto ? proto->Quality : 0;
        uint32 const vendorValue = proto ? proto->SellPrice * count : 0;
        uint32 const vendorPrice = _auctionFilterVendorMultiplier ? VendorPriceFor(proto, count) : 0;

        PartyInfo const sellerInfo = ResolveParty(seller);

        std::string buyerLine;  // empty for listings (buyer unknown)
        if (buyer)
        {
            PartyInfo const buyerInfo = ResolveParty(buyer);
            buyerLine = Acore::StringFormat("{} (GUID {}, account {}, IP {})",
                buyerInfo.name, buyer.GetCounter(), buyerInfo.account, buyerInfo.ip);
        }

        LOG_INFO("module.enhancedsupport",
            "AuctionFilter: suspicious {} - {}x [{}] (id {}, {}) for {} (vendor value {}, NPC vendor price {}) | Seller: {} ({}, account {}, IP {}) | Buyer: {}",
            event, count, itemName, itemId, QualityName(quality),
            EnhancedSupport::FormatMoney(price), EnhancedSupport::FormatMoney(vendorValue),
            vendorPrice ? EnhancedSupport::FormatMoney(vendorPrice) : "n/a",
            sellerInfo.name, seller.GetCounter(), sellerInfo.account, sellerInfo.ip,
            buyerLine.empty() ? "n/a" : buyerLine);

#ifdef HAS_CHAT_TRANSMITTER
        std::string header = Acore::StringFormat("👤 Seller: **{}** (GUID {}, account {}, IP {})",
            sellerInfo.name, seller.GetCounter(), sellerInfo.account, sellerInfo.ip);

        QueueOrBatchAuction(seller, event, std::move(header),
            AuctionBatchItem{ itemName, itemId, count, quality, price, vendorValue, vendorPrice, std::move(buyerLine) });
#endif
    }
};

// Logs (without blocking) when a newly created character's account email matches a
// configured substring pattern - surfaces bot/gold-seller accounts that register with
// recognizable email patterns. Patterns live in the auth DB and are managed like the
// mail keywords. Log-only; relayed to Discord via the ChatFilter alias.
class EnhancedSupportEmailFilter : public PlayerScript
{
public:
    EnhancedSupportEmailFilter() : PlayerScript("EnhancedSupportEmailFilter", {
        PLAYERHOOK_ON_CREATE
    }) { }

    void OnPlayerCreate(Player* player) override
    {
        if (!_enabled || !_emailFilterEnabled || _emailPatterns.empty())
            return;

        uint32 const accountId = player->GetSession()->GetAccountId();

        // Character creation is infrequent, so a single synchronous read here is fine.
        LoginDatabasePreparedStatement* stmt = LoginDatabase.GetPreparedStatement(LOGIN_GET_EMAIL_BY_ID);
        stmt->SetData(0, accountId);
        PreparedQueryResult result = LoginDatabase.Query(stmt);
        if (!result)
            return;

        std::string const email = result->Fetch()[0].Get<std::string>();
        if (email.empty())
            return;

        std::string const matched = FindMatchingEmailPattern(email);
        if (matched.empty())
            return;

        LOG_INFO("module.enhancedsupport",
            "EmailFilter: new character {} ({}) on account {} matched email pattern '{}' | email {} | IP {}",
            player->GetName(), player->GetGUID().GetCounter(), accountId, matched, email,
            player->GetSession()->GetRemoteAddress());

#ifdef HAS_CHAT_TRANSMITTER
        std::string note = Acore::StringFormat(
            "📧 **Suspicious account email** — pattern `{}`\n"
            "👤 New character: **{}** (GUID {}) | Account {} | IP {}\n"
            "✉️ Email: {}",
            matched, player->GetName(), player->GetGUID().GetCounter(),
            accountId, player->GetSession()->GetRemoteAddress(), email);
        sChatTransmitter->QueueNotification("ChatFilter", note);
#endif
    }
};

void AddEnhancedSupportScripts()
{
    new EnhancedSupportWorldScript();
    new EnhancedSupportMailFilter();
    new EnhancedSupportChatFilter();
    new EnhancedSupportLootFilter();
    new EnhancedSupportInviteFilter();
    new EnhancedSupportAuctionFilter();
    new EnhancedSupportEmailFilter();
}

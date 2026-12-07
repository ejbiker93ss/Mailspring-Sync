#pragma once
#include "json.hpp"
#include <string>
#include <cstdint>
#include <ctime>
#include <algorithm>
#include <cctype>
#include <iomanip>
#include <set>
#include <sstream>
#include <vector>
#include "SmarterMailHeaders.hpp"

namespace MoveResult {
// SmarterMail can acknowledge a move before its folder indexes expose the
// destination UID.  Keep the optimistic move stable during that bounded
// eventual-consistency window, but eventually trust a source row that never
// went away so a genuinely failed move is not hidden forever.
constexpr std::time_t pendingMoveGraceSeconds = 120;
// After this long, a message whose destination row never matched is represented
// by its own freshly listed copy (or is gone), so the stand-in can be released.
constexpr std::time_t pendingMoveExpirySeconds = 3 * pendingMoveGraceSeconds;
// The top of the UID range marks rows without a server UID. UINT32_MAX - 1 and
// UINT32_MAX - 2 are the unlink phases, which are deleted. A move waiting for
// its new UID needs a value of its own or that cleanup deletes it too.
constexpr uint32_t pendingMoveUID = UINT32_MAX - 3;
constexpr bool isServerUID(uint32_t uid) { return uid > 0 && uid <= UINT32_MAX - 5; }
inline bool sourceMayStillBeStale(std::time_t acceptedAt, std::time_t now) {
    return acceptedAt > 0 && now >= acceptedAt && now - acceptedAt < pendingMoveGraceSeconds;
}
inline uint32_t uid(const nlohmann::json & value) {
    try {
        const std::string s = value.is_string() ? value.get<std::string>() : value.dump();
        if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos) return 0;
        const auto n = std::stoull(s);
        return n > 0 && n < UINT32_MAX - 5 ? (uint32_t)n : 0;
    } catch (...) { return 0; }
}
inline uint32_t rowUID(const nlohmann::json & row) {
    for (const char * key : {"uid", "UID", "Uid"}) if (row.count(key)) return uid(row[key]);
    return 0;
}
// Only explicit old/new associations are accepted. Unlabelled parallel arrays
// cannot safely be matched to a batch by position.
inline uint32_t mapped(const nlohmann::json & node, uint32_t old, int depth = 0) {
    if (depth > 4) return 0;
    if (node.is_object()) {
        uint32_t source = 0;
        for (const char * key : {"uid", "UID", "sourceUID", "oldUid", "oldUID"})
            if (node.count(key)) { source = uid(node[key]); break; }
        if (source == old) for (const char * key : {"newUid", "newUID", "destinationUID", "destinationUid", "movedUID"})
            if (node.count(key) && uid(node[key])) return uid(node[key]);
        for (const char * key : {"destinationUIDs", "destinationUids", "newUIDs", "newUids", "mappedUIDs", "mappedUids", "movedUIDs", "movedUids"}) {
            if (node.count(key) && node[key].is_object() && node[key].count(std::to_string(old)))
                return uid(node[key][std::to_string(old)]);
        }
    }
    if (node.is_object() || node.is_array()) for (const auto & child : node) {
        uint32_t result = mapped(child, old, depth + 1);
        if (result) return result;
    }
    return 0;
}
inline std::string messageId(const nlohmann::json & row) {
    return SmarterMailHeaders::value(row, "message-id", {"messageId", "MessageId", "internetMessageId", "InternetMessageId", "internetMessageID", "messageID", "rfc822MessageId", "messageIdHeader"});
}
inline uint32_t newlyObserved(const std::vector<nlohmann::json> & rows, const std::set<uint32_t> & before, const std::string & mid) {
    const auto target = SmarterMailHeaders::ids(mid);
    if (target.empty()) return 0;
    uint32_t found = 0;
    for (const auto & row : rows) {
        auto id = rowUID(row);
        if (!id || before.count(id) || messageId(row) != target) continue;
        if (found && found != id) return 0; // Duplicate Message-IDs are ambiguous.
        found = id;
    }
    return found;
}

inline std::string lower(std::string value) {
    for (char & c : value) c = (char)std::tolower((unsigned char)c);
    return value;
}
// The first 19 characters of every SmarterMail ISO variant are local date/time.
// Apply a trailing numeric offset when present; Z values are already UTC.
inline std::time_t parseDate(const std::string & value) {
    std::tm parsed = {};
    std::istringstream input(value.substr(0, 19));
    input >> std::get_time(&parsed, "%Y-%m-%dT%H:%M:%S");
    if (input.fail()) return 0;
#if defined(_WIN32)
    std::time_t result = _mkgmtime(&parsed);
#else
    std::time_t result = timegm(&parsed);
#endif
    const auto sign = value.find_last_of("+-");
    if (sign != std::string::npos && sign > 18 && sign + 5 < value.size()) {
        try {
            const int seconds = std::stoi(value.substr(sign + 1, 2)) * 3600 + std::stoi(value.substr(sign + 4, 2)) * 60;
            result += value[sign] == '+' ? -seconds : seconds;
        } catch (...) {}
    }
    return result;
}
inline std::time_t rowDate(const nlohmann::json & row) {
    for (const char * key : {"internalDate", "date", "dateSent", "dateReceived", "receivedDate"})
        if (row.count(key) && row[key].is_string() && !row[key].get<std::string>().empty())
            return parseDate(row[key].get<std::string>());
    return 0;
}

// What survives a move. Listings usually omit the Internet Message-ID, but the
// subject, sender and internal date are unchanged by moving between folders.
struct Identity {
    std::string subject;
    std::string messageId; // normalized by SmarterMailHeaders::ids, may be empty
    std::time_t date = 0;
    std::string from;
};
inline bool sameEnvelope(const nlohmann::json & row, const Identity & identity) {
    const auto subject = row.find("subject");
    const std::string rowSubject = subject != row.end() && subject->is_string() ? subject->get<std::string>() : "";
    if (rowSubject != identity.subject) return false;
    const auto date = rowDate(row);
    if (date && identity.date && (date > identity.date ? date - identity.date : identity.date - date) > 2) return false;
    std::string sender;
    for (const char * key : {"from", "fromEmail", "fromAddress"}) if (row.count(key)) sender += lower(row[key].dump());
    return identity.from.empty() || sender.find('@') == std::string::npos ||
        sender.find(lower(identity.from)) != std::string::npos;
}
// True when a listing row is the moved message. Message-IDs decide when both
// sides have one; otherwise the whole envelope, including the date, must agree.
inline bool matches(const nlohmann::json & row, const Identity & identity) {
    const auto mid = messageId(row);
    if (!mid.empty() && !identity.messageId.empty()) return mid == identity.messageId;
    return identity.date && rowDate(row) && sameEnvelope(row, identity);
}

// Finds the one listing row for a moved message. Rows without a Message-ID are
// shortlisted by envelope and confirmed with a few detail reads.
template<typename ReadMessageId>
uint32_t movedMessageUID(const std::vector<nlohmann::json> & rows, const Identity & identity,
                         ReadMessageId readMessageId) {
    constexpr size_t maxDetailReads = 4;
    const auto & target = identity.messageId;
    std::set<uint32_t> confirmed, unchecked, datedMatches;
    for (const auto & row : rows) {
        if (!row.is_object()) continue;
        const auto id = rowUID(row);
        if (!id) continue;
        const auto mid = messageId(row);
        if (!target.empty() && !mid.empty()) {
            if (mid == target) confirmed.insert(id);
        } else if (sameEnvelope(row, identity)) {
            unchecked.insert(id);
            if (matches(row, identity)) datedMatches.insert(id);
        }
    }
    if (target.empty()) return datedMatches.size() == 1 ? *datedMatches.begin() : 0;
    if (unchecked.size() > maxDetailReads) return 0;
    for (auto id : unchecked) {
        const auto mid = readMessageId(id);
        if (mid == target) confirmed.insert(id);
        else if (mid.empty()) {
            // The server never exposes this header. Only a lone exact envelope
            // is strong enough to stand in for it.
            if (unchecked.size() != 1 || !datedMatches.count(id)) return 0;
            confirmed.insert(id);
        }
    }
    return confirmed.size() == 1 ? *confirmed.begin() : 0;
}
}

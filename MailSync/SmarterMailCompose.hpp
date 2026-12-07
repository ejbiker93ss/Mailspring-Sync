#pragma once
#include "Message.hpp"
#include "MailStore.hpp"
#include "MoveResult.hpp"
#include "SmarterMailHeaders.hpp"
#include <functional>
#include <map>
#include <random>
#include <set>

namespace SmarterMailCompose {
inline std::string attachmentNameKey(std::string filename) {
    for (char & ch : filename) {
        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    }
    return filename;
}

inline std::string uniqueAttachmentName(const std::string & filename,
                                        const std::set<std::string> & originalNames,
                                        std::set<std::string> & stagedNames) {
    if (stagedNames.insert(attachmentNameKey(filename)).second) return filename;

    const auto dot = filename.find_last_of('.');
    const bool hasExtension = dot != std::string::npos && dot > 0 && dot + 1 < filename.size();
    const auto stem = hasExtension ? filename.substr(0, dot) : filename;
    const auto extension = hasExtension ? filename.substr(dot) : "";
    for (size_t number = 2; ; ++number) {
        const auto candidate = stem + " (" + std::to_string(number) + ")" + extension;
        const auto key = attachmentNameKey(candidate);
        if (!originalNames.count(key) && stagedNames.insert(key).second) return candidate;
    }
}

inline bool usableParent(Message & draft, Message & parent) {
    return parent.accountId() == draft.accountId() && MoveResult::isServerUID(parent.remoteUID()) &&
        !parent.remoteFolder().value("path", "").empty();
}

// The normalized Internet Message-ID, or empty when the row still carries the
// local stand-in used until its headers are downloaded.
inline std::string internetId(Message & message) {
    const auto mid = message.headerMessageId();
    const auto generated = message._data.find("headerMessageIdGenerated");
    if (mid.rfind("smartermail-", 0) == 0) return "";
    if (generated != message._data.end() && generated->is_boolean() && generated->get<bool>() &&
        !message._data.value("smHydratedV1", false)) return "";
    return SmarterMailHeaders::ids(mid);
}

inline MoveResult::Identity identity(Message & message) {
    MoveResult::Identity result;
    result.subject = message.subject();
    result.messageId = internetId(message);
    result.date = message.date();
    const auto & from = message.from();
    if (from.is_array() && !from.empty() && from[0].is_object() && from[0].count("email") && from[0]["email"].is_string())
        result.from = from[0]["email"].get<std::string>();
    return result;
}

// Finds the server copy of the message being answered. Archiving a message and
// then replying is routine, and the draft can outlive the UID it was started
// from. Look for the moved copy in the folder it went to, then for any other
// copy of the same mail.
using MovedMessageLookup = std::function<uint32_t(const std::string &, const MoveResult::Identity &)>;
inline std::shared_ptr<Message> resolveParent(MailStore & store, Message & draft,
                                              const MovedMessageLookup & lookup = {}) {
    std::shared_ptr<Message> parent;
    const auto localParent = draft._data.find("replyToMessageId");
    if (localParent != draft._data.end() && localParent->is_string()) {
        parent = store.find<Message>(Query().equal("accountId", draft.accountId())
            .equal("id", localParent->get<std::string>()));
    }
    if (parent && usableParent(draft, *parent)) return parent;

    const bool forward = !draft.forwardedHeaderMessageId().empty();
    const std::string captured = forward ? draft.forwardedHeaderMessageId() : draft.replyToHeaderMessageId();
    const std::string folder = parent ? parent->remoteFolder().value("path", "") : "";
    std::set<std::string> headerIds;
    if (!captured.empty()) headerIds.insert(captured);
    if (parent && !internetId(*parent).empty()) headerIds.insert(parent->headerMessageId());

    // Ordered by local id so that choosing between copies is repeatable.
    std::map<std::string, std::shared_ptr<Message>> moved, elsewhere;
    for (const auto & mid : headerIds) {
        for (auto & candidate : store.findAll<Message>(Query().equal("accountId", draft.accountId())
            .equal("headerMessageId", mid))) {
            if (!usableParent(draft, *candidate)) continue;
            const bool sameFolder = !folder.empty() && candidate->remoteFolder().value("path", "") == folder;
            (sameFolder ? moved : elsewhere)[candidate->id()] = candidate;
        }
    }
    // Copies of a message share its Message-ID, so any of them threads a reply
    // correctly. A forward may carry the original's files; don't guess there.
    const auto choose = [&](const std::map<std::string, std::shared_ptr<Message>> & copies) {
        return copies.empty() || (forward && copies.size() > 1) ? nullptr : copies.begin()->second;
    };
    if (!moved.empty()) return choose(moved);

    const std::string capturedId = SmarterMailHeaders::ids(captured);
    if (lookup && parent && parent->remoteUID() != 0 && !folder.empty() &&
        (capturedId.empty() || internetId(*parent).empty() || capturedId == internetId(*parent))) {
        auto target = identity(*parent);
        if (target.messageId.empty()) target.messageId = capturedId;
        const auto uid = lookup(folder, target);
        if (MoveResult::isServerUID(uid)) {
            // Only the send needs these coordinates. The sync worker owns cache reconciliation.
            parent->setRemoteUID(uid);
            return parent;
        }
    }
    return choose(elsewhere);
}

inline std::string guid() {
    std::random_device random;
    const char * hex = "0123456789abcdef";
    std::string value;
    for (int i = 0; i < 32; ++i) {
        if (i == 8 || i == 12 || i == 16 || i == 20) value += '-';
        const unsigned int digit = random() & 15;
        value += hex[i == 12 ? 4 : (i == 16 ? ((digit & 3) | 8) : digit)];
    }
    return value;
}
inline std::string addresses(const nlohmann::json & contacts) {
    std::string out;
    for (const auto & contact : contacts) {
        if (!contact.is_object() || !contact.count("email") || !contact["email"].is_string()) continue;
        if (!out.empty()) out += ", ";
        out += contact["email"].get<std::string>();
    }
    return out;
}
// Threads a reply whose original is no longer on the server. Builds disagree on
// the field names, so send the spellings used by the reference client.
inline void applyThreadingHeaders(nlohmann::json & payload, Message & draft, MailStore & store) {
    std::string mid = SmarterMailHeaders::ids(draft.replyToHeaderMessageId());
    nlohmann::json chain = nlohmann::json::array();
    const auto localParent = draft._data.find("replyToMessageId");
    if (localParent != draft._data.end() && localParent->is_string()) {
        auto parent = store.find<Message>(Query().equal("accountId", draft.accountId())
            .equal("id", localParent->get<std::string>()));
        if (parent) {
            if (!internetId(*parent).empty()) mid = internetId(*parent);
            if (parent->_data.count("references") && parent->_data["references"].is_array())
                for (const auto & id : parent->_data["references"])
                    if (id.is_string()) chain.push_back(SmarterMailHeaders::ids(id.get<std::string>().find('<') == std::string::npos
                        ? "<" + id.get<std::string>() + ">" : id.get<std::string>()));
        }
    }
    if (mid.empty()) return;
    chain.push_back(mid);
    const auto trimmed = [](std::string value) { return value.substr(0, value.find_last_not_of(' ') + 1); };
    const std::string inReplyTo = trimmed(mid), references = trimmed(SmarterMailHeaders::ids(chain));
    for (const char * key : {"inReplyTo", "inReplyToHeader", "InReplyTo", "In-Reply-To"}) payload[key] = inReplyTo;
    for (const char * key : {"references", "referencesHeader", "References"}) payload[key] = references;
    const auto header = [](const char * name, const std::string & value) {
        return nlohmann::json{{"name", name}, {"value", value}, {"headerName", name}, {"headerValue", value},
            {"Name", name}, {"Value", value}, {"HeaderName", name}, {"HeaderValue", value}, {"key", name}};
    };
    payload["customHeaders"] = nlohmann::json::array({header("In-Reply-To", inReplyTo), header("References", references)});
}

// Native reply identity is the physical parent, not a cached Internet Message-ID.
// Mirrors smSendMessage's message-put payload in Smarter-Mail.
inline nlohmann::json payload(Message & draft, const std::string & owner,
                              const std::string & body, bool plaintext, Message * parent) {
    nlohmann::json result = {{"to", addresses(draft.to())}, {"cc", addresses(draft.cc())},
        {"bcc", addresses(draft.bcc())}, {"subject", draft.subject()}, {"from", ""},
        {"priority", "Normal"}, {"messageHTML", plaintext ? "" : body},
        {"messagePlainText", plaintext ? body : ""}};
    const auto importance = draft._data.count("hImportance") && draft._data["hImportance"].is_string()
        ? draft._data["hImportance"].get<std::string>() : "normal";
    if (importance == "high") result["priority"] = "High";
    if (importance == "low") result["priority"] = "Low";
    const bool forward = !draft.forwardedHeaderMessageId().empty();
    const bool reply = !forward && (!draft.replyToHeaderMessageId().empty() ||
        (draft._data.count("replyToMessageId") && draft._data["replyToMessageId"].is_string() &&
         !draft._data["replyToMessageId"].get<std::string>().empty()));
    if (reply || forward) {
        // The draft already contains the quoted message and its files. Only the
        // server-side link to the original requires a physical parent.
        if (!parent || !usableParent(draft, *parent)) return result;
        result["replyUid"] = parent->remoteUID();
        result["replyFromFolder"] = parent->remoteFolder()["path"];
        result["replyOwner"] = owner;
        result[forward ? "isForward" : "isReply"] = true;
        result["actions"] = {{forward ? "Forwarded" : "Replied", true}};
    }
    // No Message-ID, In-Reply-To, or References overrides: the server derives
    // them from the linked parent. See applyThreadingHeaders for the exception.
    return result;
}
}

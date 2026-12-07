#include "ReplyHeaders.hpp"
#include "MoveResult.hpp"
#include "SmarterMailCompose.hpp"
#include "SmarterMailHeaders.hpp"
#include "MailProcessor.hpp"
#include "ThreadUtils.h"
#include <cassert>
#include <iostream>
using namespace mailcore;
using namespace nlohmann;

int main() {
  try {
    spdlog::stdout_logger_mt("logger"); SetThreadName("test"); AutoreleasePool pool;
    MailStore store; store.migrate();
    // Reuse the normal insertion path so cache identity and MIME serialization
    // are exercised together, not just a string-building imitation.
    Folder folder("inbox", "account", 0); folder.setPath("INBOX"); folder.setRole("inbox");
    store.save(&folder);
    auto remote = new IMAPMessage(); remote->autorelease(); remote->setUid(42);
    remote->header()->setMessageID(MCSTR("smartermail-INBOX-42"));
    remote->header()->setSubject(MCSTR("Ticket")); remote->header()->setDate(1700000000);
    remote->header()->setFrom(Address::addressWithMailbox(MCSTR("support@example.invalid")));
    auto account = std::make_shared<Account>(json{{"id", "account"}, {"provider", "imap"}, {"settings", {{"imap_host", "example.invalid"}}}});
    MailProcessor processor(account, &store);
    Message parent = *processor.insertMessage(remote, folder, time(0));
    auto draftData = parent.toJSON(); draftData["rthMsgId"] = "smartermail-INBOX-42"; draftData["replyToMessageId"] = parent.id();
    Message draft(draftData);
    // The server-managed API path must not copy the HTML-escaped cached MID
    // from the reported failure into outgoing RFC headers.
    draft._data["rthMsgId"] = "&lt;Ticket.CASE@HelpDesk&gt;";
    auto native = SmarterMailCompose::payload(draft, "me@example.invalid", "reply body", true, &parent);
    assert(native["replyUid"].is_number_unsigned() && native["replyUid"] == 42);
    assert(native["replyFromFolder"] == "INBOX" && native["replyOwner"] == "me@example.invalid");
    assert(native["actions"]["Replied"] == true && native["isReply"] == true);
    assert(native["messagePlainText"] == "reply body" && native["messageHTML"] == "");
    // A reply whose original is gone still sends, threaded by its own headers.
    auto unlinked = SmarterMailCompose::payload(draft, "me@example.invalid", "reply", true, nullptr);
    SmarterMailCompose::applyThreadingHeaders(unlinked, draft, store);
    assert(!unlinked.count("replyUid") && !unlinked.count("isReply") && unlinked["messagePlainText"] == "reply");
    assert(unlinked["inReplyTo"] == "<Ticket.CASE@HelpDesk>" && unlinked["references"] == "<Ticket.CASE@HelpDesk>");
    for (const char * key : {"headers", "messageId", "Message-ID", "inReplyTo", "references", "In-Reply-To", "References"}) assert(!native.count(key));
    assert(SmarterMailHeaders::ids("&lt;Ticket.CASE@HelpDesk&gt;") == "<Ticket.CASE@HelpDesk> ");
    const auto guid = SmarterMailCompose::guid();
    assert(guid.size() == 36 && guid[14] == '4' && guid[8] == '-');
    draft._data["rthMsgId"] = "smartermail-INBOX-42";
    auto parse = [](const std::string & raw) {return MessageParser::messageParserWithData(Data::dataWithBytes(raw.data(), (unsigned int)raw.size()))->header();};
    int fetches = 0;
    auto fetch = [&](Message * target) {
        assert(target->remoteUID() == 42); ++fetches;
        return parse("Message-ID: <Parent.CASE@HelpDesk>\r\nReferences: <Ticket.ROOT@HelpDesk> <Middle@Host>\r\n\r\n");
    };
    MessageBuilder builder; builder.header()->setMessageID(MCSTR("New.Unique@SummerMail")); builder.setTextBody(MCSTR("Reply"));
    ReplyHeaders::apply(builder.header(), draft, &store, true, fetch);
    assert(fetches == 1);
    auto header = MessageParser::messageParserWithData(builder.data())->header();
    assert(std::string(header->messageID()->UTF8Characters()) == "New.Unique@SummerMail");
    assert(std::string(((String *)header->inReplyTo()->objectAtIndex(0))->UTF8Characters()) == "Parent.CASE@HelpDesk");
    assert(header->references()->count() == 3);
    assert(std::string(((String *)header->references()->objectAtIndex(0))->UTF8Characters()) == "Ticket.ROOT@HelpDesk");
    // The UI still has the placeholder, but the stable local identity resolves
    // the now-hydrated parent without another network request.
    ReplyHeaders::apply(builder.header(), draft, &store, true, fetch); assert(fetches == 1);
    auto old = store.find<Message>(Query().equal("id", parent.id()));
    old->_data.erase("references"); store.save(old.get());
    ReplyHeaders::apply(builder.header(), draft, &store, false, fetch); assert(fetches == 2);
    old = store.find<Message>(Query().equal("id", parent.id()));
    old->_data["references"] = json::array(); old->_data["rthMsgId"] = "<RootOnly@Host>"; store.save(old.get());
    ReplyHeaders::apply(builder.header(), draft, &store, false, fetch);
    assert(builder.header()->references()->count() == 2); assert(fetches == 2);
    assert(std::string(((String *)builder.header()->references()->objectAtIndex(0))->UTF8Characters()) == "RootOnly@Host");
    draftData.erase("replyToMessageId"); draftData["rthMsgId"] = "smartermail-missing-1";
    Message invalid(draftData);
    bool rejected = false;
    try {ReplyHeaders::apply(builder.header(), invalid, &store, false, fetch);} catch (const SyncException &) {rejected = true;}
    assert(rejected);
    draftData["rthMsgId"] = nullptr; draftData["replyToMessageId"] = nullptr;
    Message newDraft(draftData); MessageBuilder newBuilder;
    ReplyHeaders::apply(newBuilder.header(), newDraft, &store, false, fetch);
    assert(!newBuilder.header()->inReplyTo() || newBuilder.header()->inReplyTo()->count() == 0);
    assert(fetches == 2);
    auto fresh = SmarterMailCompose::payload(newDraft, "me@example.invalid", "<b>new</b>", false, nullptr);
    assert(!fresh.count("actions") && !fresh.count("replyUid") && fresh["messageHTML"] == "<b>new</b>");
    draft._data["fwdMsgId"] = "parent@host";
    auto forward = SmarterMailCompose::payload(draft, "me@example.invalid", "forward", true, &parent);
    assert(forward["actions"]["Forwarded"] == true && !forward.count("isReply"));
    auto placeholderData = parent.toJSON();
    placeholderData["id"] = "cached-placeholder";
    placeholderData["v"] = 0;
    placeholderData["hMsgId"] = "forward-parent@example.invalid";
    placeholderData["remoteUID"] = UINT32_MAX - 1;
    Message placeholder(placeholderData); store.save(&placeholder);
    auto physicalData = placeholderData;
    physicalData["id"] = "archive-copy";
    physicalData["v"] = 0;
    physicalData["remoteUID"] = 2126;
    Message physical(physicalData); store.save(&physical);
    auto forwardData = draft.toJSON();
    forwardData["id"] = "forward-draft";
    forwardData["replyToMessageId"] = placeholder.id();
    forwardData["fwdMsgId"] = "forward-parent@example.invalid";
    forwardData["to"] = json::array({{{"email", "reports@example.invalid"}}});
    Message staleForward(forwardData);
    auto movedData = placeholderData;
    movedData["id"] = "pending-move";
    movedData["remoteFolder"]["path"] = "Archive";
    movedData["smPendingMove"] = {{"destinationFolder", "Archive"}, {"messageId", "<forward-parent@example.invalid> "}};
    Message pendingMove(movedData); store.save(&pendingMove);
    auto pendingDraftData = forwardData;
    pendingDraftData["replyToMessageId"] = pendingMove.id();
    Message pendingDraft(pendingDraftData);
    auto lookup = [&](const std::string & destination, const MoveResult::Identity & identity) {
        const auto mid = identity.messageId;
        assert(destination == "Archive" && identity.subject == "Ticket" && mid == "<forward-parent@example.invalid> ");
        return MoveResult::movedMessageUID({{{"uid", 2143}, {"subject", "Ticket"}},
                                           {{"uid", 2144}, {"subject", "Ticket"}}}, identity,
            [&](uint32_t uid) { return uid == 2143 ? mid : std::string("<different@example.invalid> "); });
    };
    auto movedParent = SmarterMailCompose::resolveParent(store, pendingDraft, lookup);
    assert(movedParent && movedParent->id() == pendingMove.id());
    auto movedForward = SmarterMailCompose::payload(pendingDraft, "me@example.invalid", "forward", true, movedParent.get());
    assert(movedForward["replyUid"] == 2143 && movedForward["replyFromFolder"] == "Archive");
    assert(movedForward["actions"]["Forwarded"] == true);
    pendingDraft._data.erase("fwdMsgId");
    pendingDraft._data["rthMsgId"] = "forward-parent@example.invalid";
    movedParent = SmarterMailCompose::resolveParent(store, pendingDraft, lookup);
    auto movedReply = SmarterMailCompose::payload(pendingDraft, "me@example.invalid", "reply", true, movedParent.get());
    assert(movedReply["replyUid"] == 2143 && movedReply["actions"]["Replied"] == true);
    assert(store.find<Message>(Query().equal("id", pendingMove.id()))->remoteUID() == UINT32_MAX - 1);
    auto recovered = SmarterMailCompose::resolveParent(store, staleForward);
    assert(recovered && recovered->id() == physical.id());
    auto recoveredPayload = SmarterMailCompose::payload(staleForward, "me@example.invalid", "forward", true, recovered.get());
    assert(recoveredPayload["replyUid"] == 2126 && recoveredPayload["actions"]["Forwarded"] == true);
    auto duplicateData = physicalData;
    duplicateData["id"] = "second-physical-copy";
    duplicateData["v"] = 0;
    Message duplicate(duplicateData); store.save(&duplicate);
    assert(!SmarterMailCompose::resolveParent(store, staleForward));
    // Either copy threads a reply correctly, so duplicates must not block one.
    Message staleReply(forwardData);
    staleReply._data.erase("fwdMsgId");
    staleReply._data["rthMsgId"] = "forward-parent@example.invalid";
    assert(SmarterMailCompose::resolveParent(store, staleReply)->id() == physical.id());
    const std::string quotedForward = "<p>Forwarded message</p><blockquote>Original body</blockquote>";
    auto standalone = SmarterMailCompose::payload(staleForward, "me@example.invalid", quotedForward, false, nullptr);
    assert(standalone["to"] == "reports@example.invalid" && standalone["messageHTML"] == quotedForward);
    for (const char * key : {"replyUid", "replyFromFolder", "replyOwner", "isReply", "isForward", "actions"}) {
        assert(!standalone.count(key));
    }
    duplicateData["aid"] = "different-account";
    Message otherAccount(duplicateData); store.remove(&duplicate); store.save(&otherAccount);
    assert(SmarterMailCompose::resolveParent(store, staleForward)->id() == physical.id());
    assert(ReplyHeaders::canonical("<Parent.CASE@HelpDesk>") == "Parent.CASE@HelpDesk");
    assert(ReplyHeaders::canonical("parent@host\r\nBcc: victim@host").empty());
    std::cout << "PASS: serialized reply MIME preserves exact parent, full ticket references, fresh ID; stale caches heal and placeholders cannot send\n";
    std::cout << "PASS: native SmarterMail payload uses numeric parent UID, folder, owner and reply/forward action, with no RFC header overrides\n";
    std::cout << "PASS: standalone forward preserves its recipient and quoted body when no unique original can be resolved\n";
    std::cout << "PASS: send uses the verified Archive UID immediately after a move without changing the sync cache\n";
  } catch (const std::exception & ex) { std::cerr << ex.what() << std::endl; return 1; }
}

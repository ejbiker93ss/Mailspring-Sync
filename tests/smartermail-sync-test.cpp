// Drives the real sync worker and task processor against scripts/smartermail-mock-server.cjs.
#include "MailUtils.hpp"
#include "MoveResult.hpp"
#include "NetworkRequestUtils.hpp"
#include "SmarterMailClient.hpp"
#include "SyncException.hpp"
#include "SyncWorker.hpp"
#include "TaskProcessor.hpp"
#include "ThreadUtils.h"
#include <iostream>
#include <set>
#include <thread>

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << "FAILED line " << __LINE__ << ": " #condition << std::endl; std::exit(1); } } while (0)

static std::string server;

static json control(const json & command) {
    const auto body = command.dump();
    return PerformJSONRequest(CreateJSONRequest(server + "/control", "POST", "", body.c_str()));
}
// Requests received since the last look.
static std::vector<json> takeRequests() {
    const json state = control({{"op", "state"}});
    return state["requests"].get<std::vector<json>>();
}
static std::shared_ptr<Account> accountOn(const std::string & url, const std::string & id = "sm-test") {
    return std::make_shared<Account>(json{{"id", id}, {"provider", "smartermail"}, {"emailAddress", "me@example.invalid"},
        {"settings", {{"smartermail_server", url}, {"imap_host", "127.0.0.1"}, {"imap_username", "me"}, {"imap_password", "test"}}}});
}

int main(int argc, char ** argv) {
  try {
    CHECK(argc == 2);
    server = std::string("http://127.0.0.1:") + argv[1];
    spdlog::stdout_logger_mt("logger");
    SetThreadName("test");
    AutoreleasePool pool;
    MailStore store;
    store.migrate();
    auto account = accountOn(server);
    IMAPSession session;
    TaskProcessor tasks(account, &store, &session);
    auto worker = std::make_unique<SyncWorker>(account);

    const auto inFolder = [&](const std::string & path) {
        std::vector<std::shared_ptr<Message>> found;
        for (auto & message : store.findAll<Message>(Query().equal("accountId", account->id())))
            if (message->remoteFolder().value("path", "") == path) found.push_back(message);
        return found;
    };
    const auto bySubject = [&](const std::string & subject) {
        std::vector<std::shared_ptr<Message>> found;
        for (auto & message : store.findAll<Message>(Query().equal("accountId", account->id())))
            if (message->subject() == subject) found.push_back(message);
        return found;
    };
    const auto run = [&](const std::string & name, const json & data) {
        Task task(name, account->id(), data);
        tasks.performLocal(&task);
        tasks.performRemote(&task);
        const auto result = task.toJSON();
        return result.count("error") ? result["error"] : json();
    };
    const auto folderNamed = [&](const std::string & path) {
        return store.find<Folder>(Query().equal("accountId", account->id()).equal("path", path))->toJSON();
    };
    const auto draftJSON = [&](const std::string & mid, Message * parent) {
        json draft = {{"aid", account->id()}, {"v", 0}, {"fwdMsgId", nullptr}, {"rthMsgId", nullptr}, {"hMsgId", mid}, {"subject", "Draft " + mid}, {"body", "Hello"}, {"plaintext", true},
            {"to", {{{"email", "you@example.invalid"}}}}, {"from", {{{"email", "me@example.invalid"}}}}};
        if (parent) {
            draft["replyToMessageId"] = parent->id();
            draft["rthMsgId"] = parent->headerMessageId();
            draft["threadId"] = parent->threadId();
        }
        return draft;
    };
    const auto saveDraft = [&](const json & draft) {
        CHECK(run("SyncbackDraftTask", {{"draft", draft}}).is_null());
        return MailUtils::idForDraftHeaderMessageId(account->id(), draft["hMsgId"]);
    };
    const auto byId = [&](const std::string & id) { return store.find<Message>(Query().equal("id", id)); };
    const auto serverUid = [&](const std::string & folder, const std::string & subject) -> uint32_t {
        const json state = control({{"op", "state"}});
        for (const auto & row : state["folders"][folder]) if (row["subject"] == subject) return row["uid"];
        return 0;
    };

    for (const char * name : {"Archive", "Deleted Items", "Drafts", "Sent Items"}) control({{"op", "seed"}, {"folder", name}, {"count", 0}});
    control({{"op", "seed"}, {"folder", "Inbox"}, {"count", 8}});
    // Newer mail already in Archive pushes a moved message below the first page.
    control({{"op", "seed"}, {"folder", "Archive"}, {"count", 260}, {"first", 300}, {"subject", "Old"}});
    worker->syncNow();
    CHECK(inFolder("Inbox").size() == 8 && inFolder("Archive").size() == 260);

    // The reported failure: archive a conversation, then send a reply to it.
    auto original = bySubject("Message 3").front();
    const auto replyJSON = draftJSON("reply@example.invalid", original.get());
    const auto replyId = saveDraft(replyJSON);
    CHECK(byId(replyId)->threadId() == original->threadId());
    CHECK(run("ChangeFolderTask", {{"threadIds", {original->threadId()}}, {"folder", folderNamed("Archive")}}).is_null());
    auto moved = byId(original->id());
    CHECK(moved->remoteUID() == MoveResult::pendingMoveUID && moved->_data["smPendingMove"]["sourceUid"] == 3);
    CHECK(moved->clientFolder()["path"] == "Archive" && moved->syncUnsavedChanges() == 0);
    CHECK(byId(replyId)->remoteUID() == 0 && byId(replyId)->clientFolder()["path"] == "Drafts");
    auto sending = replyJSON;
    sending["id"] = replyId;
    CHECK(run("SendDraftTask", {{"draft", sending}}).is_null());
    const auto archivedUid = serverUid("Archive", "Message 3");
    auto sent = control({{"op", "state"}})["sent"];
    CHECK(sent.size() == 1 && sent[0]["replyUid"] == archivedUid && sent[0]["replyFromFolder"] == "Archive" && sent[0]["isReply"] == true);
    CHECK(!byId(replyId));
    std::cout << "PASS: a reply sent right after archiving links to the archived original" << std::endl;

    // Further changes before the next sync reach the moved message too.
    CHECK(run("ChangeUnreadTask", {{"messageIds", {original->id()}}, {"unread", false}}).is_null());
    bool markedMoved = false;
    for (const auto & request : takeRequests())
        if (request["path"] == "mail/messages-patch") markedMoved = request["body"].dump().find(std::to_string(archivedUid)) != std::string::npos;
    CHECK(markedMoved);
    worker->syncNow();
    CHECK(bySubject("Message 3").size() == 1);
    moved = byId(original->id());
    CHECK(moved && moved->remoteUID() == archivedUid && !moved->_data.count("smPendingMove"));
    auto trashed = bySubject("Message 4").front();
    CHECK(run("ChangeFolderTask", {{"messageIds", {trashed->id()}}, {"folder", folderNamed("Deleted Items")}}).is_null());
    CHECK(run("ChangeFolderTask", {{"messageIds", {trashed->id()}}, {"folder", folderNamed("Inbox")}}).is_null());
    worker->syncNow();
    CHECK(bySubject("Message 4").size() == 1 && byId(trashed->id())->remoteUID() == serverUid("Inbox", "Message 4"));
    std::cout << "PASS: moved messages keep one local row, accept changes immediately and adopt their new UID" << std::endl;

    // A draft that exists only here is not "missing" from the server.
    const auto localDraft = saveDraft(draftJSON("local@example.invalid", nullptr));
    const auto legacyDraft = saveDraft(draftJSON("legacy@example.invalid", nullptr));
    auto unlinked = byId(legacyDraft);
    unlinked->setRemoteUID(UINT32_MAX - 1);
    store.save(unlinked.get());
    worker = std::make_unique<SyncWorker>(account);
    for (int pass = 0; pass < 32; ++pass) worker->syncNow(); // includes a deep scan
    CHECK(byId(localDraft) && byId(localDraft)->remoteUID() == 0);
    CHECK(byId(legacyDraft) && byId(legacyDraft)->remoteUID() == 0);
    control({{"op", "state"}});
    const json discarded = {{"messageIds", {localDraft, legacyDraft}}};
    CHECK(run("DestroyDraftTask", discarded).is_null());
    for (const auto & request : takeRequests()) CHECK(request["path"] != "mail/delete-messages");
    CHECK(bySubject("Deleting...").empty());
    std::cout << "PASS: local drafts survive every scan, recover if already unlinked, and discard locally" << std::endl;

    // Mail deleted elsewhere disappears.
    control({{"op", "remove"}, {"folder", "Inbox"}, {"uids", {1}}});
    for (int pass = 0; pass < 3; ++pass) worker->syncNow();
    CHECK(bySubject("Message 1").empty() && inFolder("Inbox").size() == 6);

    // An original deleted from the server must not block the reply.
    auto vanished = bySubject("Message 2").front();
    vanished->_data["hMsgId"] = "Inbox.2@example.invalid";
    vanished->setRemoteUID(UINT32_MAX - 1);
    store.save(vanished.get());
    control({{"op", "remove"}, {"folder", "Inbox"}, {"uids", {2}}});
    // Moving it can't succeed, and must not leave it looking moved.
    CHECK(run("ChangeFolderTask", {{"messageIds", {vanished->id()}}, {"folder", folderNamed("Archive")}})["key"] == "move-unconfirmed");
    CHECK(byId(vanished->id())->clientFolder()["path"] == "Inbox" && byId(vanished->id())->syncUnsavedChanges() == 0);
    CHECK(run("SendDraftTask", {{"draft", draftJSON("orphan@example.invalid", vanished.get())}}).is_null());
    sent = control({{"op", "state"}})["sent"];
    CHECK(sent.size() == 2 && !sent[1].count("replyUid") && sent[1]["inReplyTo"] == "<Inbox.2@example.invalid>");
    for (int pass = 0; pass < 3; ++pass) worker->syncNow();
    CHECK(bySubject("Message 2").empty());
    std::cout << "PASS: server deletions are applied and a reply to a deleted original still sends" << std::endl;

    // Brief outages and expired tokens recover inside the same pass.
    control({{"op", "fault"}, {"path", "folders/list-email-folders"}, {"status", 502}, {"times", 2}});
    control({{"op", "expireToken"}});
    worker->syncNow();
    // A folder the server refuses doesn't stop the others or lose its mail.
    control({{"op", "fault"}, {"path", "mail/messages"}, {"folder", "Archive"}, {"status", 403}, {"times", 1000}});
    control({{"op", "seed"}, {"folder", "Sent Items"}, {"count", 1}, {"first", 900}, {"subject", "Sent"}});
    const auto archived = inFolder("Archive").size();
    for (int pass = 0; pass < 3; ++pass) worker->syncNow();
    CHECK(inFolder("Sent Items").size() == 1 && inFolder("Archive").size() == archived);
    control({{"op", "clearFaults"}});
    // A proxy page returned with HTTP 200 is not an empty folder.
    control({{"op", "fault"}, {"path", "mail/messages"}, {"times", 1000}, {"body", {{"totalCount", 0}}}});
    std::string failure;
    try { worker->syncNow(); } catch (const SyncException & ex) { failure = ex.key; CHECK(const_cast<SyncException &>(ex).isRetryable()); }
    CHECK(failure == "smartermail-invalid-listing");
    control({{"op", "clearFaults"}});
    // The same page during sign-in doesn't mean the password is wrong.
    control({{"op", "expireToken"}});
    control({{"op", "fault"}, {"path", "auth/authenticate-user"}, {"times", 1}, {"body", {{"text", "maintenance"}}}});
    failure = "";
    try { worker->syncNow(); } catch (SyncException & ex) { failure = ex.key; CHECK(ex.isRetryable()); }
    CHECK(failure == "smartermail-invalid-response");
    // Nor is a folder that looks empty once, while its index is rebuilt.
    control({{"op", "fault"}, {"path", "mail/messages"}, {"folder", "Archive"}, {"times", 1}, {"body", {{"results", json::array()}, {"totalCount", 0}}}});
    for (int pass = 0; pass < 3; ++pass) worker->syncNow();
    CHECK(inFolder("Archive").size() == archived);
    std::cout << "PASS: outages, expired tokens, refused folders and bad listings never drop cached mail" << std::endl;

    // Nothing left this computer, so the send can be retried without checking Sent.
    TaskProcessor offline(accountOn("http://127.0.0.1:1"), &store, &session);
    Task offlineSend("SendDraftTask", account->id(), {{"draft", draftJSON("offline@example.invalid", nullptr)}});
    offline.performRemote(&offlineSend);
    CHECK(offlineSend.toJSON()["error"]["key"] == "smartermail-send-offline");
    // The same holds when signing in is what failed.
    auto signedOut = accountOn("http://127.0.0.1:1", "sm-signed-out");
    Folder drafts("signed-out-drafts", signedOut->id(), 0);
    drafts.setPath("Drafts"); drafts.setRole("drafts"); store.save(&drafts);
    auto signedOutDraft = draftJSON("signed-out@example.invalid", nullptr);
    signedOutDraft["aid"] = signedOut->id();
    Task signedOutSend("SendDraftTask", signedOut->id(), {{"draft", signedOutDraft}});
    TaskProcessor(signedOut, &store, &session).performRemote(&signedOutSend);
    CHECK(signedOutSend.toJSON()["error"]["key"] == "smartermail-send-offline");
    // An accepted connection with a failed answer is ambiguous and is never repeated.
    control({{"op", "state"}});
    control({{"op", "fault"}, {"path", "mail/message-put"}, {"status", 502}, {"times", 5}});
    CHECK(run("SendDraftTask", {{"draft", draftJSON("ambiguous@example.invalid", nullptr)}})["key"] == "smartermail-send-unconfirmed");
    int submissions = 0;
    for (const auto & request : takeRequests()) submissions += request["path"] == "mail/message-put";
    CHECK(submissions == 1);
    control({{"op", "clearFaults"}});
    // A well-formed JSON response can still lack confirmation.
    control({{"op", "fault"}, {"path", "mail/message-put"}, {"times", 1}, {"body", {{"notice", "maintenance"}}}});
    const auto unconfirmedDraft = draftJSON("unconfirmed@example.invalid", nullptr);
    const auto unconfirmedId = saveDraft(unconfirmedDraft);
    auto unconfirmedSend = unconfirmedDraft;
    unconfirmedSend["id"] = unconfirmedId;
    CHECK(run("SendDraftTask", {{"draft", unconfirmedSend}})["key"] == "smartermail-send-unconfirmed");
    CHECK(byId(unconfirmedId));
    submissions = 0;
    for (const auto & request : takeRequests()) submissions += request["path"] == "mail/message-put";
    CHECK(submissions == 1);
    std::cout << "PASS: an offline send says so and an ambiguous send is submitted once" << std::endl;

    // A body download that started earlier keeps the user's newer read state.
    auto stale = bySubject("Message 5").front(), current = byId(stale->id());
    current->setUnread(!stale->isUnread());
    store.save(current.get());
    stale->setSnippet("downloaded");
    CHECK(stale->refreshMutableState(&store));
    store.save(stale.get());
    CHECK(byId(stale->id())->isUnread() == current->isUnread() && byId(stale->id())->snippet() == "downloaded");

    std::set<std::string> ids;
    for (int i = 0; i < 4; ++i) std::thread([&]() { ids.insert(MailUtils::idRandomlyGenerated()); }).join();
    CHECK(ids.size() == 4);
    std::cout << "PASS: late downloads keep newer changes and generated ids are unique on every thread" << std::endl;

    // Mailboxes past 20,000 messages finish scanning and then stay cheap.
    control({{"op", "seed"}, {"folder", "Inbox"}, {"count", 20500}, {"first", 100000}, {"subject", "Bulk"}});
    worker->syncNow();
    SQLite::Statement count(store.db(), "SELECT COUNT(*) FROM Message WHERE accountId = 'sm-test' AND remoteUID BETWEEN 100000 AND 120499");
    count.executeStep();
    CHECK(count.getColumn(0).getInt() == 20500);
    worker->syncNow();
    control({{"op", "state"}});
    worker->syncNow();
    int listings = 0;
    for (const auto & request : takeRequests()) listings += request["path"] == "mail/messages";
    CHECK(listings == 5); // one page for each folder
    std::cout << "PASS: a folder of more than 20,000 messages completes and then needs one request per pass" << std::endl;
    std::exit(0);
  } catch (SyncException & ex) { std::cerr << ex.toJSON().dump() << std::endl; return 1;
  } catch (const std::exception & ex) { std::cerr << ex.what() << std::endl; return 1; }
}

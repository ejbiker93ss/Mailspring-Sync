
//  SyncWorker.cpp
//  MailSync
//
//  Created by Ben Gotow on 6/15/17.
//  Copyright © 2017 Foundry 376. All rights reserved.
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the SummerMail-Sync package.
//
#include <algorithm>
#include <chrono>
#include <functional>
#include <iomanip>
#include <map>
#include <set>

#include "SyncWorker.hpp"
#include "MailUtils.hpp"
#include "MailStoreTransaction.hpp"
#include "Folder.hpp"
#include "Label.hpp"
#include "File.hpp"
#include "Task.hpp"
#include "TaskProcessor.hpp"
#include "Account.hpp"
#include "constants.h"
#include "ProgressCollectors.hpp"
#include "SyncException.hpp"
#include "NetworkRequestUtils.hpp"
#include "XOAuth2TokenManager.hpp"
#include "FolderSyncPolicy.hpp"
#include "SmarterMailClient.hpp"
#include "SmarterMailCompose.hpp"
#include "SmarterMailHeaders.hpp"
#include "SmarterMailRawMessage.hpp"
#include "MoveResult.hpp"


#define CACHE_CLEANUP_INTERVAL      60 * 60
#define SHALLOW_SCAN_INTERVAL       60 * 2
#define DEEP_SCAN_INTERVAL          60 * 10

#define MAX_FULL_HEADERS_REQUEST_SIZE  1024
#define FULL_HEADERS_BATCH_SIZE        100
#define MODSEQ_TRUNCATION_THRESHOLD 4000
#define MODSEQ_TRUNCATION_UID_COUNT 12000

// These keys are saved to the folder object's "localState".
// Starred keys are used in the client to show sync progress.
#define LS_BUSY                     "busy"           // *
#define LS_UIDNEXT                  "uidnext"        // *
#define LS_SYNCED_MIN_UID           "syncedMinUID"   // *
#define LS_BODIES_PRESENT           "bodiesPresent"  // *
#define LS_BODIES_WANTED            "bodiesWanted"   // *
#define LS_LAST_CLEANUP             "lastCleanup"
/// IMPORTANT: deep/shallow are only used for some IMAP servers
#define LS_LAST_SHALLOW             "lastShallow"
#define LS_LAST_DEEP                "lastDeep"
#define LS_HIGHESTMODSEQ            "highestmodseq"
#define LS_UIDVALIDITY              "uidvalidity"
#define LS_UIDVALIDITY_RESET_COUNT  "uidvalidityResetCount"
#define LS_MESSAGE_COUNT            "messageCount"

using namespace mailcore;
using namespace std;

static string graphUrlEncode(const string & value) {
    CURL *curl = curl_easy_init();
    char *encoded = curl_easy_escape(curl, value.c_str(), (int)value.size());
    string result = encoded ? encoded : "";
    if (encoded) curl_free(encoded);
    curl_easy_cleanup(curl);
    return result;
}

static uint32_t graphRemoteUID(const string & value) {
    uint32_t hash = 2166136261u;
    for (unsigned char c : value) {
        hash ^= c;
        hash *= 16777619u;
    }
    return hash == 0 ? 1 : hash;
}

static time_t graphDate(const string & value) {
    if (value.empty()) return time(0);
    tm parsed = {};
    istringstream input(value.substr(0, 19));
    input >> get_time(&parsed, "%Y-%m-%dT%H:%M:%S");
    if (input.fail()) return time(0);
#if defined(_WIN32)
    return _mkgmtime(&parsed);
#else
    return timegm(&parsed);
#endif
}

static Address * graphAddress(const json & recipient) {
    if (!recipient.is_object() || !recipient.count("emailAddress")) return nullptr;
    const json & email = recipient["emailAddress"];
    string address = email.value("address", "");
    if (address.empty()) return nullptr;
    string name = email.value("name", "");
    return Address::addressWithDisplayName(AS_MCSTR(name), AS_MCSTR(address));
}

static Array * graphAddresses(const json & recipients) {
    Array * result = new Array();
    if (recipients.is_array()) {
        for (const auto & recipient : recipients) {
            Address * address = graphAddress(recipient);
            if (address) result->addObject(address);
        }
    }
    return result;
}

static IMAPMessage * graphMessage(const json & remote) {
    IMAPMessage * message = new IMAPMessage();
    const string graphId = remote.value("id", "");
    message->setUid(graphRemoteUID(graphId));

    MessageFlag flags = MessageFlagNone;
    if (remote.value("isRead", false)) flags = (MessageFlag)(flags | MessageFlagSeen);
    if (remote.value("isDraft", false)) flags = (MessageFlag)(flags | MessageFlagDraft);
    if (remote.count("flag") && remote["flag"].value("flagStatus", "") == "flagged") {
        flags = (MessageFlag)(flags | MessageFlagFlagged);
    }
    message->setFlags(flags);

    MessageHeader * header = message->header();
    string messageId = remote.value("internetMessageId", "");
    if (messageId.empty()) messageId = "graph-" + graphId;
    header->setMessageID(AS_MCSTR(messageId));
    header->setSubject(AS_MCSTR(remote.value("subject", "No Subject")));
    time_t received = graphDate(remote.value("receivedDateTime", ""));
    header->setDate(received);
    header->setReceivedDate(received);
    if (remote.count("from")) header->setFrom(graphAddress(remote["from"]));
    header->setTo(graphAddresses(remote.value("toRecipients", json::array())));
    header->setCc(graphAddresses(remote.value("ccRecipients", json::array())));
    header->setBcc(graphAddresses(remote.value("bccRecipients", json::array())));
    header->setReplyTo(graphAddresses(remote.value("replyTo", json::array())));
    return message;
}

static string smString(const json & value, initializer_list<const char *> keys) {
    for (const char * key : keys) {
        if (!value.count(key) || value[key].is_null()) continue;
        if (value[key].is_string()) return value[key].get<string>();
        if (value[key].is_number_integer() || value[key].is_number_unsigned()) return value[key].dump();
    }
    return "";
}

static bool smBool(const json & value, initializer_list<const char *> keys) {
    for (const char * key : keys) {
        if (!value.count(key) || value[key].is_null()) continue;
        if (value[key].is_boolean()) return value[key].get<bool>();
        if (value[key].is_number_integer()) return value[key].get<int>() != 0;
        if (value[key].is_string()) {
            string text = value[key].get<string>();
            transform(text.begin(), text.end(), text.begin(), ::tolower);
            return text == "true" || text == "1" || text == "yes";
        }
    }
    return false;
}

static uint32_t smUID(const json & value) {
    string text = smString(value, {"uid", "UID", "Uid"});
    if (text.empty()) return 0;
    try {
        unsigned long parsed = stoul(text);
        return parsed > UINT32_MAX ? 0 : (uint32_t)parsed;
    } catch (...) { return 0; }
}

static Address * smAddress(const json & value) {
    string email;
    string name;
    if (value.is_object()) {
        email = smString(value, {"email", "emailAddress", "address"});
        name = smString(value, {"name", "displayName"});
    } else if (value.is_string()) {
        string text = value.get<string>();
        size_t open = text.rfind('<');
        size_t close = text.rfind('>');
        if (open != string::npos && close > open) {
            name = text.substr(0, open);
            email = text.substr(open + 1, close - open - 1);
            while (!name.empty() && isspace((unsigned char)name.back())) name.pop_back();
            while (!name.empty() && isspace((unsigned char)name.front())) name.erase(name.begin());
            if (name.size() >= 2 && name.front() == '"' && name.back() == '"') name = name.substr(1, name.size() - 2);
        } else email = text;
    }
    if (email.empty()) return nullptr;
    return name.empty() ? Address::addressWithMailbox(AS_MCSTR(email))
                        : Address::addressWithDisplayName(AS_MCSTR(name), AS_MCSTR(email));
}

static Array * smAddresses(const json & value) {
    Array * result = Array::array();
    if (value.is_array()) {
        for (const auto & item : value) {
            Address * address = smAddress(item);
            if (address) result->addObject(address);
        }
    } else if (value.is_string()) {
        string text = value.get<string>();
        string part;
        stringstream input(text);
        while (getline(input, part, ',')) {
            Address * address = smAddress(part);
            if (address) result->addObject(address);
        }
    } else {
        Address * address = smAddress(value);
        if (address) result->addObject(address);
    }
    return result;
}

static size_t smRecipientCount(Message * message) {
    return message->to().size() + message->cc().size() + message->bcc().size();
}

static void fillSmRecipients(json & contacts, Array * addresses) {
    if (!contacts.empty() || !addresses) return;
    for (unsigned int i = 0; i < addresses->count(); ++i) {
        auto address = (Address *)addresses->objectAtIndex(i);
        if (!address || !address->mailbox() || address->mailbox()->length() == 0) continue;
        if (contacts.is_null()) contacts = json::array();
        contacts.push_back(MailUtils::contactJSONFromAddress(address));
    }
}

static void fillSmRecipients(Message * message, MessageHeader * header) {
    fillSmRecipients(message->to(), header->to());
    fillSmRecipients(message->cc(), header->cc());
    fillSmRecipients(message->bcc(), header->bcc());
}

static void fillSmRecipients(Message * message, const string & headers) {
    if (headers.empty()) return;
    const string mime = headers + "\r\n";
    auto parser = MessageParser::messageParserWithData(Data::dataWithBytes(mime.data(), (unsigned int)mime.size()));
    if (parser) fillSmRecipients(message, parser->header());
}

static time_t smDate(const json & remote) {
    const time_t date = MoveResult::rowDate(remote);
    return date ? date : time(0);
}

// Cuts at a character boundary; half a UTF-8 sequence cannot be saved as JSON.
static string smSnippet(const string & preview) {
    size_t length = min<size_t>(preview.size(), 400);
    while (length < preview.size() && length > 0 && ((unsigned char)preview[length] & 0xC0) == 0x80) --length;
    return preview.substr(0, length);
}

static IMAPMessage * smMessage(const json & remote, const string & folderPath) {
    uint32_t uid = smUID(remote);
    IMAPMessage * message = new IMAPMessage();
    message->setUid(uid);
    MessageFlag flags = MessageFlagNone;
    if (smBool(remote, {"isSeen", "isRead", "read", "seen"})) flags = (MessageFlag)(flags | MessageFlagSeen);
    if (smBool(remote, {"isDraft", "draft"})) flags = (MessageFlag)(flags | MessageFlagDraft);
    if (smBool(remote, {"flag", "isFlagged", "flagged"})) flags = (MessageFlag)(flags | MessageFlagFlagged);
    if (smBool(remote, {"answered", "isAnswered"})) flags = (MessageFlag)(flags | MessageFlagAnswered);
    message->setFlags(flags);

    MessageHeader * header = message->header();
    string messageId = smString(remote, {"internetMessageId", "internetMessageID", "rfc822MessageId", "messageID", "messageIdHeader"});
    if (messageId.empty()) messageId = "smartermail-" + folderPath + "-" + to_string(uid);
    header->setMessageID(AS_MCSTR(messageId));
    header->setSubject(AS_MCSTR(smString(remote, {"subject"})));
    time_t date = smDate(remote);
    header->setDate(date);
    header->setReceivedDate(date);
    json from = remote.count("from") ? remote["from"] : json();
    Address * fromAddress = smAddress(from);
    if (!fromAddress) {
        json fallback = {{"email", smString(remote, {"fromEmail", "fromAddress"})}, {"name", smString(remote, {"fromName", "fromDisplayName"})}};
        fromAddress = smAddress(fallback);
    }
    if (fromAddress) header->setFrom(fromAddress);
    header->setTo(smAddresses(remote.value("to", remote.value("toEmail", json()))));
    header->setCc(smAddresses(remote.value("cc", json())));
    header->setBcc(smAddresses(remote.value("bcc", json())));
    header->setReplyTo(smAddresses(remote.value("replyTo", json())));
    const string headers = SmarterMailHeaders::mime(remote) + "\r\n";
    auto parsed = MessageParser::messageParserWithData(Data::dataWithBytes(headers.data(), (unsigned int)headers.size()));
    if (!parsed->header()->isMessageIDAutoGenerated()) header->setMessageID(parsed->header()->messageID());
    header->setReferences(parsed->header()->references());
    header->setInReplyTo(parsed->header()->inReplyTo());
    return message;
}

static string smFolderRole(string path) {
    string leaf = path.substr(path.find_last_of('/') == string::npos ? 0 : path.find_last_of('/') + 1);
    transform(leaf.begin(), leaf.end(), leaf.begin(), ::tolower);
    if (leaf == "inbox") return "inbox";
    if (leaf == "sent" || leaf == "sent items" || leaf == "sent mail") return "sent";
    if (leaf == "drafts" || leaf == "draft") return "drafts";
    if (leaf == "deleted items" || leaf == "trash") return "trash";
    if (leaf == "junk email" || leaf == "junk" || leaf == "spam") return "spam";
    if (leaf == "archive" || leaf == "archives") return "archive";
    return "";
}


SyncWorker::SyncWorker(shared_ptr<Account> account) :
    store(new MailStore()),
    account(account),
    unlinkPhase(1),
    iterationsSinceLaunch(0),
    logger(spdlog::get("logger")),
    processor(new MailProcessor(account, store)),
    session(IMAPSession())
{
    store->setStreamDelay(500);
}

void SyncWorker::configure()
{
    if (account->usesMicrosoftGraph() || account->usesSmarterMailAPI()) return;
    // For accounts connecting with XOAuth2, this function may
    // make HTTP requests so it's important this function is called
    // within the thread retry handlers.
    MailUtils::configureSessionForAccount(session, account);
}

bool SyncWorker::supportsIdle()
{
    return account->usesMicrosoftGraph() || account->usesSmarterMailAPI() || session.isIdleEnabled();
}

void SyncWorker::idleInterrupt()
{
    // called on main / random threads to interrupt idle
    // do not call functions from here to avoid accidentally running on two threads!
    std::unique_lock<std::mutex> lck(idleMtx);
    idleShouldReloop = true;
    session.interruptIdle();
    idleCv.notify_one();
}

void SyncWorker::idleQueueBodiesToSync(vector<string> & ids) {
    // called on main thread
    std::unique_lock<std::mutex> lck(idleMtx);
    for (string & id : ids) {
        idleFetchBodyIDs.push_back(id);
    }
}

void SyncWorker::waitForAPIWork()
{
    // idleInterrupt signals idleCv, not MailUtils' background sleep CV.
    // Keep the predicate and wait under idleMtx so a click arriving just
    // before we sleep is remembered instead of losing its notification.
    unique_lock<mutex> lock(idleMtx);
    idleCv.wait_for(lock, chrono::seconds(30), [this]() {
        return idleShouldReloop.load() || !idleFetchBodyIDs.empty();
    });
    idleShouldReloop = false;
}

void SyncWorker::idleCycleIteration()
{
    if (account->usesSmarterMailAPI()) {
        // Foreground results should reach the renderer immediately; background
        // folder scans retain their normal 500 ms batching window.
        store->setStreamDelay(0);
        TaskProcessor taskProcessor { account, store, nullptr };
        taskProcessor.cleanupOldTasksAtRuntime();
        auto tasks = store->findAll<Task>(Query().equal("accountId", account->id()).equal("status", "remote"));
        for (auto & task : tasks) taskProcessor.performRemote(task.get());

        // Check for queued sends again between body downloads. The wait returns
        // immediately while more requested bodies are pending.
        string id;
        {
            unique_lock<mutex> lock(idleMtx);
            if (!idleFetchBodyIDs.empty()) {
                id = idleFetchBodyIDs.back();
                idleFetchBodyIDs.pop_back();
            }
        }
        if (!id.empty()) {
            auto message = store->find<Message>(Query().equal("id", id));
            try {
                if (message) syncSmarterMailMessageBody(message.get());
            } catch (const SyncException & ex) {
                // This worker also sends, moves and flags mail. Letting the error
                // out would pause all of that because one body was unavailable.
                logger->warn("SmarterMail body unavailable for {} ({})", id, ex.key);
            } catch (const json::exception & ex) {
                logger->warn("SmarterMail returned an unexpected body response for {} ({})", id, ex.what());
            }
        }
        waitForAPIWork();
        return;
    }
    if (account->usesMicrosoftGraph()) {
        while (true) {
            string id;
            {
                std::unique_lock<std::mutex> lck(idleMtx);
                if (idleFetchBodyIDs.empty()) break;
                id = idleFetchBodyIDs.back();
                idleFetchBodyIDs.pop_back();
            }
            auto message = store->find<Message>(Query().equal("id", id));
            if (message) syncMicrosoftGraphMessageBody(message.get());
        }
        TaskProcessor taskProcessor { account, store, nullptr };
        taskProcessor.cleanupOldTasksAtRuntime();
        auto tasks = store->findAll<Task>(Query().equal("accountId", account->id()).equal("status", "remote"));
        for (auto & task : tasks) taskProcessor.performRemote(task.get());
        waitForAPIWork();
        return;
    }
    // Run body requests from the client
    while (true) {
        string id;
        {
            std::unique_lock<std::mutex> lck(idleMtx);
            if (idleFetchBodyIDs.empty()) {
                break;
            }
            id = idleFetchBodyIDs.back();
            idleFetchBodyIDs.pop_back();
        }
        Query byId = Query().equal("id", id);
        auto msg = store->find<Message>(byId);
        if (msg.get() != nullptr) {
            logger->info("Fetching body for message ID {}", msg->id());

            // Check if session is connected before attempting fetch
            if (session.isDisconnected()) {
                logger->warn("IMAP session not connected, connecting before body fetch");
                ErrorCode connectErr = ErrorCode::ErrorNone;
                session.connectIfNeeded(&connectErr);
                if (connectErr != ErrorCode::ErrorNone) {
                    logger->error("Failed to connect for body fetch: {}", ErrorCodeToTypeMap[connectErr]);
                    continue;
                }
                session.loginIfNeeded(&connectErr);
                if (connectErr != ErrorCode::ErrorNone) {
                    logger->error("Failed to login for body fetch: {}", ErrorCodeToTypeMap[connectErr]);
                    continue;
                }
            }

            syncMessageBody(msg.get());
        }
    }

    if (idleShouldReloop) {
        idleShouldReloop = false;
        return;
    }
    
    // Connect and login to the IMAP server
    
    ErrorCode err = ErrorCode::ErrorNone;
    session.connectIfNeeded(&err);
    if (err != ErrorCode::ErrorNone) {
        throw SyncException(err, "connectIfNeeded");
    }
    
    if (idleShouldReloop) {
        idleShouldReloop = false;
        return;
    }

    session.loginIfNeeded(&err);
    if (err != ErrorCode::ErrorNone) {
        throw SyncException(err, "loginIfNeeded");
    }

    if (idleShouldReloop) {
        idleShouldReloop = false;
        return;
    }

    // Run tasks ready for performRemote. This is set up in an odd way
    // because we want tasks created when a task runs to also be run
    // immediately. (eg: A SendDraftTask queueing a SyncbackMetadataTask)
    //
    vector<shared_ptr<Task>> tasks;
    TaskProcessor processor { account, store, &session };

    // Ensure our pile of completed tasks doesn't grow unbounded
    processor.cleanupOldTasksAtRuntime();

    // Find tasks ready for "remote" that we haven't processed yet in this pass
    int rowid = -1;
    SQLite::Statement statement(store->db(), "SELECT rowid, data FROM Task WHERE accountId = ? AND status = \"remote\" AND rowid > ?");

    do {
        tasks = {};
        statement.bind(1, account->id());
        statement.bind(2, rowid);
        while (statement.executeStep()) {
            tasks.push_back(make_shared<Task>(statement));
            rowid = max(rowid, statement.getColumn("rowid").getInt());
        }
        statement.reset();
        for (auto & task : tasks) {
            processor.performRemote(task.get());
        }
    } while (tasks.size() > 0);

    if (idleShouldReloop) {
        idleShouldReloop = false;
        return;
    }

    // Identify the preferred idle folder (inbox / all)
    
    Query q = Query().equal("accountId", account->id()).equal("role", "inbox");
    auto inbox = store->find<Folder>(q);
    if (inbox.get() == nullptr) {
        Query q = Query().equal("accountId", account->id()).equal("role", "all");
        inbox = store->find<Folder>(q);
        if (inbox.get() == nullptr) {
            throw SyncException("no-inbox", "There is no inbox or all folder to IDLE on.", false);
        }
    }
    json inboxInitialStatus { inbox->localStatus() };
    
    if (idleShouldReloop) {
        idleShouldReloop = false;
        return;
    }
    
    // Check for mail in the preferred idle folder (inbox / all)
    // Must verify both key presence AND that value is a number (not null) to prevent
    // JSON type_error exception when calling .get<uint32_t>() below
    bool hasStartedSyncingFolder = inbox->localStatus().count(LS_SYNCED_MIN_UID) > 0 &&
                                   inbox->localStatus()[LS_SYNCED_MIN_UID].is_number();

    if (hasStartedSyncingFolder) {
        // Process VANISHED notifications received during the previous IDLE session.
        // The server sends VANISHED during IDLE when messages are expunged, but won't
        // re-report them in the subsequent FETCH CHANGEDSINCE since it considers this
        // connection already informed. We must process them here before they're lost.
        IndexSet * idleVanished = session.idleVanishedMessages();
        if (idleVanished != NULL && idleVanished->count() > 0) {
            logger->info("Processing {} VANISHED UIDs from IDLE on {}", idleVanished->count(), inbox->path());
            vector<Query> queries = MailUtils::queriesForUIDRangesInIndexSet(inbox->id(), idleVanished);
            for (Query & query : queries) {
                this->processor->unlinkMessagesMatchingQuery(query, unlinkPhase);
            }
        }

        String path = AS_MCSTR(inbox->path());
        IMAPFolderStatus remoteStatus = session.folderStatus(&path, &err);

        if (err != ErrorCode::ErrorNone) {
            throw SyncException(err, "idleCycleIteration - folderStatus");
        }
        if (!FolderSyncPolicy::statusIsUsable(remoteStatus.uidValidity(), remoteStatus.uidNext())) {
            throw SyncException(
                "invalid-folder-status",
                "The IMAP server returned an unusable folder status for " + inbox->path(),
                true);
        }

        // Note: If we have CONDSTORE but don't have QRESYNC, this if/else may result
        // in us not seeing "vanished" messages until the next shallow sync iteration.
        // Right now I think that's fine.
        if (session.storedCapabilities()->containsIndex(IMAPCapabilityCondstore)) {
            syncFolderChangesViaCondstore(*inbox, remoteStatus, false);
        } else {
            uint32_t uidnext = remoteStatus.uidNext();
            uint32_t syncedMinUID = inbox->localStatus()[LS_SYNCED_MIN_UID].get<uint32_t>();
            uint32_t bottomUID = store->fetchMessageUIDAtDepth(*inbox, 100, uidnext);
            if (bottomUID < syncedMinUID) { bottomUID = syncedMinUID; }
            // Guard against underflow if uidnext <= bottomUID (server inconsistency)
            if (uidnext > bottomUID) {
                syncFolderUIDRange(*inbox, RangeMake(bottomUID, uidnext - bottomUID), false);
            }
            inbox->localStatus()[LS_LAST_SHALLOW] = time(0);
            inbox->localStatus()[LS_UIDNEXT] = uidnext;
        }

        syncMessageBodies(*inbox, remoteStatus);
        
        store->saveFolderStatus(inbox.get(), inboxInitialStatus);
    }

    // Idle on the folder
    
    if (idleShouldReloop) {
        idleShouldReloop = false;
        return;
    }
    if (session.setupIdle()) {
        logger->info("Idling on folder {}", inbox->path());
        String path = AS_MCSTR(inbox->path());
        session.idle(&path, 0, &err);
        session.unsetupIdle();
        logger->info("Idle exited with code {}", err);
        
        // Ben Note: We don't throw these errors because Yandex (maybe others) abruptly and
        // randomly close IDLE connections - and that's ok! The point is to idle "for a while"
        // and then reconnect and idle again. If the reconnect fails on the next iteration,
        // /that/ error will propagate up and trigger the `retryable=true` flow.
    } else {
        logger->info("Connection does not support idling. Locking until more to do...");
        std::unique_lock<std::mutex> lck(idleMtx);
        idleCv.wait(lck);
    }
}

// Background Behaviors

void SyncWorker::markAllFoldersBusy() {
    logger->info("Marking all folders as `busy`");
    {
        MailStoreTransaction transaction(store, "markAllFoldersBusy");
        auto allLocalFolders = store->findAll<Folder>(Query().equal("accountId", account->id()));
        for (auto f : allLocalFolders) {
            f->localStatus()[LS_BUSY] = true;
            store->save(f.get());
        }
        transaction.commit();
    }
}


bool SyncWorker::syncNow()
{
    AutoreleasePool pool;
    if (account->usesSmarterMailAPI()) {
        try {
            return syncSmarterMailMessages();
        } catch (const json::exception & ex) {
            // An unexpected field in one response must not stop the account.
            throw SyncException("smartermail-invalid-response", ex.what(), true);
        }
    }
    if (account->usesMicrosoftGraph()) return syncMicrosoftGraphMessages();
    bool syncAgainImmediately = false;

    vector<shared_ptr<Folder>> folders = syncFoldersAndLabels();
    bool hasCondstore = session.storedCapabilities()->containsIndex(IMAPCapabilityCondstore);
    bool hasQResync = session.storedCapabilities()->containsIndex(IMAPCapabilityQResync);

    // iCloud's QRESYNC implementation has known issues: it returns malformed VANISHED
    // responses and doesn't send the ENABLED untagged response per RFC. This causes
    // messages to be incorrectly detected as deleted. Disable QRESYNC for iCloud.
    // See: https://developer.apple.com/forums/thread/694251
    if (account->isICloud() && hasQResync) {
        logger->info("Disabling QRESYNC for iCloud account due to known server compatibility issues");
        hasQResync = false;
    }

    // Identify folders to sync. On Gmail, labels are mapped to IMAP folders and
    // we only want to sync all, spam, and trash.
    
    array<string, 7> roleOrder{"inbox", "sent", "drafts", "all", "archive", "trash", "spam"};
    sort(folders.begin(), folders.end(), [&roleOrder](const shared_ptr<Folder> lhs, const shared_ptr<Folder> rhs) {
        ptrdiff_t lhsRank = find(roleOrder.begin(), roleOrder.end(), lhs->role()) - roleOrder.begin();
        ptrdiff_t rhsRank = find(roleOrder.begin(), roleOrder.end(), rhs->role()) - roleOrder.begin();
        return lhsRank < rhsRank;
    });
    
    for (auto & folder : folders) {
        json & localStatus = folder->localStatus();
        json initialLocalStatus = localStatus; // note: json not json&
        
        String path = AS_MCSTR(folder->path());
        ErrorCode err = ErrorCode::ErrorNone;
        IMAPFolderStatus remoteStatus = session.folderStatus(&path, &err);
        bool firstChunk = false;

        if (err != ErrorNone) {
            logger->warn("SyncNow: unable to get folder status for {} ({}), skipping...", folder->path(), ErrorCodeToTypeMap[err]);
            continue;
        }
        if (!FolderSyncPolicy::statusIsUsable(remoteStatus.uidValidity(), remoteStatus.uidNext())) {
            logger->warn(
                "SyncNow: IMAP server returned an unusable folder status for {} (uidvalidity={}, uidnext={}), skipping...",
                folder->path(), remoteStatus.uidValidity(), remoteStatus.uidNext());
            continue;
        }
        
        // Step 1: Check folder UIDValidity
        if (localStatus.empty() || localStatus[LS_UIDVALIDITY].is_null()) {
            // We're about to fetch the top N UIDs in the folder and start working backwards in time.
            // When we eventually finish and start using CONDSTORE, this will be the highestmodseq
            // from the /oldest/ synced block of UIDs, ensuring we see changes.
            localStatus[LS_HIGHESTMODSEQ] = remoteStatus.highestModSeqValue();
            localStatus[LS_UIDVALIDITY] = remoteStatus.uidValidity();
            localStatus[LS_UIDVALIDITY_RESET_COUNT] = 0;
            localStatus[LS_UIDNEXT] = remoteStatus.uidNext();
            localStatus[LS_SYNCED_MIN_UID] = remoteStatus.uidNext();
            localStatus[LS_LAST_SHALLOW] = 0;
            localStatus[LS_LAST_DEEP] = 0;
            localStatus[LS_MESSAGE_COUNT] = remoteStatus.messageCount();
            firstChunk = true;
        }
        
        // Step 1.5: Should we skip this folder?
        // On ProtonMail we use a container folder, all messages are duplicated into All Mail.
        // They need to be skipped and added to that folder on the client side if necessary.
        // Note: Check for containerFolder so Gmail "All Mail" is still synced.
        if (account->containerFolder() != "" && folder->path() == "All Mail") {
            logger->info("SyncNow: skipped ProtonMail global folder {}", folder->path());
            localStatus[LS_LAST_SHALLOW] = time(0); // pretend we synced now
            localStatus[LS_LAST_DEEP] = time(0);
            localStatus[LS_BODIES_WANTED] = 0; // pretend we want no message contents
            localStatus[LS_SYNCED_MIN_UID] = 1; // pretend we have scanned all the way to the oldest message
            localStatus[LS_UIDNEXT] = remoteStatus.uidNext();
            localStatus[LS_MESSAGE_COUNT] = remoteStatus.messageCount();
            store->saveFolderStatus(folder.get(), initialLocalStatus);
            continue;
        }

        if (localStatus[LS_UIDVALIDITY].get<uint32_t>() != remoteStatus.uidValidity()) {
            // UID Invalidity means that the UIDs the server previously reported for messages
            // in this folder can no longer be used. To recover from this, we need to:
            //
            // 1) Set remoteUID to the "UNLINKED" value for every message in the folder
            // 2) Run a 'deep' scan which will refetch the metadata for the messages,
            //    compute the SummerMail message IDs and re-map local models to remote UIDs.
            //
            // Notes:
            // - It's very important that this not generate deltas - because we're only changing
            //   the folderRemoteUID it should not broadcast this update to the Electron app.
            //
            // - UIDNext must be reset to the updated remote value
            //
            // - syncedMinUID must be reset to something and we set it to zero. If we haven't
            //   finished the initial scan of the folder yet, this could result in the creation
            //   of a huge number of Message models all at once and flood the app. Hopefully
            //   this scenario is rare.
            logger->warn("UIDInvalidity! Resetting remoteFolderUIDs, rebuilding index. This may take a moment...");
            processor->unlinkMessagesMatchingQuery(Query().equal("remoteFolderId", folder->id()), unlinkPhase);
            syncFolderUIDRange(*folder, RangeMake(1, UINT64_MAX), false);

            if (localStatus.count(LS_UIDVALIDITY_RESET_COUNT) == 0) {
                localStatus[LS_UIDVALIDITY_RESET_COUNT] = 1;
            }
            localStatus[LS_UIDVALIDITY_RESET_COUNT] = localStatus[LS_UIDVALIDITY_RESET_COUNT].get<uint32_t>() + 1;
            localStatus[LS_HIGHESTMODSEQ] = remoteStatus.highestModSeqValue();
            localStatus[LS_UIDVALIDITY] = remoteStatus.uidValidity();
            localStatus[LS_UIDNEXT] = remoteStatus.uidNext();
            localStatus[LS_SYNCED_MIN_UID] = 1;
            localStatus[LS_LAST_SHALLOW] = time(0);
            localStatus[LS_LAST_DEEP] = time(0);
            localStatus[LS_MESSAGE_COUNT] = remoteStatus.messageCount();
            
            store->saveFolderStatus(folder.get(), initialLocalStatus);
            continue;
        }
        
        // Step 2: Initial sync. Until we reach UID 1, we grab chunks of messages
        uint32_t syncedMinUID = localStatus[LS_SYNCED_MIN_UID].get<uint32_t>();
        uint32_t chunkSize = firstChunk ? 750 : 5000;

        if (syncedMinUID > 1) {
            // The UID value space is sparse, meaning there can be huge gaps where there are no
            // messages. If the folder indicates UIDNext is 100000 but there are only 100 messages,
            // go ahead and fetch them all in one chunk. Otherwise, scan the UID space in chunks,
            // ensuring we never bite off more than we can chew.
            uint32_t chunkMinUID = syncedMinUID > chunkSize ? syncedMinUID - chunkSize : 1;
            if (remoteStatus.messageCount() < chunkSize) {
                chunkMinUID = 1;
            }
            syncFolderUIDRange(*folder, RangeMake(chunkMinUID, syncedMinUID - chunkMinUID), true);
            localStatus[LS_SYNCED_MIN_UID] = chunkMinUID;
            syncedMinUID = chunkMinUID;
        }
        
        // Step 3: A) Retrieve new messages  B) update existing messages  C) delete missing messages
        // CONDSTORE, when available, does A + B.
        // QRESYNC, when available, does C.
        bool hasSavedMessageCount = localStatus.count(LS_MESSAGE_COUNT) > 0 &&
                                    localStatus[LS_MESSAGE_COUNT].is_number_unsigned();
        uint32_t savedMessageCount = hasSavedMessageCount
            ? localStatus[LS_MESSAGE_COUNT].get<uint32_t>()
            : remoteStatus.messageCount();
        bool folderCountChanged = FolderSyncPolicy::shouldForceShallowScan(
            hasQResync, hasSavedMessageCount, savedMessageCount, remoteStatus.messageCount());

        if (hasCondstore) {
            // CONDSTORE handles new messages and flag changes even when QRESYNC is
            // unavailable. QRESYNC only determines whether removals are included.
            syncFolderChangesViaCondstore(*folder, remoteStatus, true);
        }

        if (!hasQResync) {
            uint32_t remoteUidnext = remoteStatus.uidNext();
            uint32_t localUidnext = localStatus[LS_UIDNEXT].get<uint32_t>();
            bool newMessages = !hasCondstore && remoteUidnext > localUidnext;
            bool timeForDeepScan = (iterationsSinceLaunch > 0) && (time(0) - localStatus[LS_LAST_DEEP].get<time_t>() > DEEP_SCAN_INTERVAL);
            bool timeForShallowScan = !timeForDeepScan &&
                (folderCountChanged || time(0) - localStatus[LS_LAST_SHALLOW].get<time_t>() > SHALLOW_SCAN_INTERVAL);

            // Okay. If there are new messages in the folder (UIDnext has increased), do a heavy fetch of
            // those /AND/ get the bodies. This ensures people see both very quickly, which is important.
            //
            // This could potentially grab zillions of messages, in which case syncFolderUIDRange will
            // bail out and the next "deep" scan will pick up the ones we skipped.
            //
            if (newMessages) {
                vector<shared_ptr<Message>> synced{};
                syncFolderUIDRange(*folder, RangeMake(localUidnext, remoteUidnext - localUidnext), true, &synced);
                
                if ((folder->role() == "inbox") || (folder->role() == "all")) {
                    // if UIDs are ascending, flip them so we download the newest (highest) UID bodies first
                    if (synced.size() > 1 && synced[0]->remoteUID() < synced[1]->remoteUID()) {
                        std::reverse(synced.begin(), synced.end());
                    }
                    int count = 0;
                    for (auto msg : synced) {
                        if (!msg->isInInbox()) {
                            continue; // skip "all mail" that is not in inbox
                        }
                        syncMessageBody(msg.get());
                        if (count++ > 30) { break; }
                    }
                }
            }
            
            if (timeForShallowScan) {
                // note: we use local uidnext here, because we just fetched everything between
                // localUIDNext and remoteUIDNext so fetching that section again would just slow us down.
                uint32_t bottomUID = store->fetchMessageUIDAtDepth(*folder, 399, localUidnext);
                if (bottomUID < syncedMinUID) {
                    bottomUID = syncedMinUID;
                }
                // Guard against underflow if remoteUidnext <= bottomUID (server inconsistency)
                if (remoteUidnext > bottomUID) {
                    syncFolderUIDRange(*folder, RangeMake(bottomUID, remoteUidnext - bottomUID), false);
                }
                localStatus[LS_LAST_SHALLOW] = time(0);
                localStatus[LS_UIDNEXT] = remoteUidnext;
            }
            
            if (timeForDeepScan) {
                syncFolderUIDRange(*folder, RangeMake(syncedMinUID, UINT64_MAX), false);
                localStatus[LS_LAST_SHALLOW] = time(0);
                localStatus[LS_LAST_DEEP] = time(0);
                localStatus[LS_UIDNEXT] = remoteUidnext;
            }
        }

        localStatus[LS_MESSAGE_COUNT] = remoteStatus.messageCount();
        
        bool moreToDo = false;

        // Retrieve some message bodies. We do this concurrently with the full header
        // scan so the user sees snippets on some messages quickly.
        if (syncMessageBodies(*folder, remoteStatus)) {
            moreToDo = true;
        }
        if (syncedMinUID > 1) {
            moreToDo = true;
        }
        
        // Update cache metrics and cleanup bodies we don't want anymore.
        // these queries are expensive so we do this infrequently and increment
        // blindly as we download bodies.
        time_t lastCleanup = localStatus.count(LS_LAST_CLEANUP) ? localStatus[LS_LAST_CLEANUP].get<time_t>() : 0;
        if (syncedMinUID == 1 && (time(0) - lastCleanup > CACHE_CLEANUP_INTERVAL)) {
            cleanMessageCache(*folder);
            localStatus[LS_LAST_CLEANUP] = time(0);
        }

        // Save a general flag that indicates whether we're still doing stuff
        // like syncing message bodies. Set to true below.
        localStatus[LS_BUSY] = moreToDo;
        syncAgainImmediately = syncAgainImmediately || moreToDo;

        // Save the folder - note that helper methods above mutated localStatus.
        // Avoid the save if we can, because this creates a lot of noise in the client.
        store->saveFolderStatus(folder.get(), initialLocalStatus);
    }
    
    // We've just unlinked a bunch of messages with PHASE A, now we'll delete the ones
    // with PHASE B. This ensures anything we /just/ discovered was missing gets one
    // cycle to appear in another folder before we decide it's really, really gone.
    unlinkPhase = unlinkPhase == 1 ? 2 : 1;
    logger->info("Sync loop deleting unlinked messages with phase {}.", unlinkPhase);
    processor->deleteMessagesStillUnlinkedFromPhase(unlinkPhase);
    
    logger->info("Sync loop complete.");
    iterationsSinceLaunch += 1;

    return syncAgainImmediately;
}

void SyncWorker::ensureRootSummerMailFolder(vector<string> containerFolderComponents, Array * remoteFolders)
{
    auto components = Array::array();
    for (string containerFolderComponent : containerFolderComponents) {
      components->addObject(AS_MCSTR(containerFolderComponent));
    }
    
    String * desiredPath = session.defaultNamespace()->pathForComponents(components);
    
    bool exists = false;
    for (int ii = ((int)remoteFolders->count()) - 1; ii >= 0; ii--) {
        IMAPFolder * remote = (IMAPFolder *)remoteFolders->objectAtIndex(ii);
        if (remote->path()->isEqual(desiredPath)) {
            exists = true;
        }
    }
    
    if (!exists) {
        ErrorCode err = ErrorCode::ErrorNone;
        session.createFolder(desiredPath, &err);
        if (err) {
            logger->error("Could not create SummerMail container folder: {}. {}", desiredPath->UTF8Characters(), ErrorCodeToTypeMap[err]);
        } else {
            logger->error("Created SummerMail container folder: {}.", desiredPath->UTF8Characters());
        }
    }
}

vector<shared_ptr<Folder>> SyncWorker::syncMicrosoftGraphFolders()
{
    logger->info("Syncing Microsoft Graph folder list...");
    auto token = SharedXOAuth2TokenManager()->partsForAccount(account).accessToken;
    const vector<pair<string, string>> knownFolders = {
        {"inbox", "inbox"}, {"archive", "archive"}, {"drafts", "drafts"},
        {"sentitems", "sent"}, {"deleteditems", "trash"}, {"junkemail", "spam"}
    };

    map<string, string> rolesByGraphId;
    for (const auto & known : knownFolders) {
        string url = MicrosoftGraphBaseURL(account) + "/mailFolders/" + known.first +
            "?$select=id";
        json remote = PerformJSONRequest(CreateMicrosoftGraphRequest(url, "GET", token));
        string graphId = remote.value("id", "");
        if (!graphId.empty()) rolesByGraphId[graphId] = known.second;
    }

    vector<shared_ptr<Folder>> folders;
    vector<pair<string, string>> pages = {{
        MicrosoftGraphBaseURL(account) + "/mailFolders?$top=100&includeHiddenFolders=true&$select=id,displayName,totalItemCount,unreadItemCount,parentFolderId,childFolderCount",
        ""
    }};
    for (size_t pageIndex = 0; pageIndex < pages.size(); pageIndex++) {
        json response = PerformJSONRequest(CreateMicrosoftGraphRequest(pages[pageIndex].first, "GET", token));
        if (!response.count("value") || !response["value"].is_array()) continue;
        MailStoreTransaction transaction(store, "syncMicrosoftGraphFolders");
        for (const auto & remote : response["value"]) {
            string graphId = remote.value("id", "");
            if (graphId.empty()) continue;
            string displayName = remote.value("displayName", "Folder");
            string path = pages[pageIndex].second.empty()
                ? displayName : pages[pageIndex].second + "/" + displayName;
            string localId = MailUtils::idForFolder(account->id(), "graph:" + graphId);
            auto local = store->find<Folder>(Query().equal("id", localId));
            if (!local) local = make_shared<Folder>(localId, account->id(), 0);
            local->setPath(path);
            local->setRole(rolesByGraphId.count(graphId) ? rolesByGraphId[graphId] : "");
            local->localStatus()["graphId"] = graphId;
            local->localStatus()["graphParentId"] = remote.value("parentFolderId", "");
            local->localStatus()["total"] = remote.value("totalItemCount", 0);
            local->localStatus()["unread"] = remote.value("unreadItemCount", 0);
            local->localStatus()[LS_BUSY] = false;
            store->save(local.get());
            folders.push_back(local);

            if (remote.value("childFolderCount", 0) > 0) {
                pages.push_back({
                    MicrosoftGraphBaseURL(account) + "/mailFolders/" + graphUrlEncode(graphId) +
                        "/childFolders?$top=100&includeHiddenFolders=true&$select=id,displayName,totalItemCount,unreadItemCount,parentFolderId,childFolderCount",
                    path
                });
            }
        }
        transaction.commit();
        if (response.count("@odata.nextLink") && response["@odata.nextLink"].is_string()) {
            pages.push_back({response["@odata.nextLink"].get<string>(), pages[pageIndex].second});
        }
    }
    return folders;
}

bool SyncWorker::syncMicrosoftGraphMessages()
{
    auto token = SharedXOAuth2TokenManager()->partsForAccount(account).accessToken;
    auto folders = store->findAll<Folder>(Query().equal("accountId", account->id()));
    bool hasMoreInitialPages = false;

    for (auto & folder : folders) {
        json & status = folder->localStatus();
        if (!status.count("graphId") || !status["graphId"].is_string()) continue;

        string url;
        if (status.count("graphNextLink") && status["graphNextLink"].is_string() &&
            !status["graphNextLink"].get<string>().empty()) {
            url = status["graphNextLink"].get<string>();
        } else if (status.count("graphDeltaLink") && status["graphDeltaLink"].is_string() &&
                   !status["graphDeltaLink"].get<string>().empty()) {
            url = status["graphDeltaLink"].get<string>();
        } else {
            url = MicrosoftGraphBaseURL(account) + "/mailFolders/" +
                graphUrlEncode(status["graphId"].get<string>()) +
                "/messages/delta?$top=100&$select=id,internetMessageId,conversationId,subject,from,toRecipients,ccRecipients,bccRecipients,replyTo,receivedDateTime,isRead,flag,bodyPreview,hasAttachments,isDraft,parentFolderId";
        }

        json response = PerformJSONRequest(CreateMicrosoftGraphRequest(url, "GET", token));
        if (!response.count("value") || !response["value"].is_array()) continue;

        // MailProcessor owns the transaction for each insert/update. Do not wrap
        // the Graph page in another transaction: SQLite does not support nested
        // BEGIN statements, and insertFallbackToUpdateMessage() deliberately
        // starts its own transaction to keep thread/message updates atomic.
        for (const auto & remote : response["value"]) {
            string graphId = remote.value("id", "");
            if (graphId.empty()) continue;
            if (remote.count("@removed")) {
                auto localMessages = store->findAll<Message>(Query().equal("accountId", account->id()).equal("remoteFolderId", folder->id()));
                for (auto & local : localMessages) {
                    if (local->graphId() == graphId) {
                        store->remove(local.get());
                        break;
                    }
                }
                continue;
            }
            IMAPMessage * graph = graphMessage(remote);
            auto local = processor->insertFallbackToUpdateMessage(graph, *folder, time(0));
            local->setGraphId(graphId);
            local->setSnippet(remote.value("bodyPreview", ""));
            local->setSyncedAt(time(0));
            store->save(local.get());
            graph->release();
        }

        if (response.count("@odata.nextLink") && response["@odata.nextLink"].is_string()) {
            status["graphNextLink"] = response["@odata.nextLink"];
            hasMoreInitialPages = true;
        } else {
            status["graphNextLink"] = "";
            if (response.count("@odata.deltaLink") && response["@odata.deltaLink"].is_string()) {
                status["graphDeltaLink"] = response["@odata.deltaLink"];
            }
        }
        store->save(folder.get());
    }
    return hasMoreInitialPages;
}

void SyncWorker::syncMicrosoftGraphMessageBody(Message * message)
{
    string graphId = message->graphId();
    if (graphId.empty()) return;
    auto token = SharedXOAuth2TokenManager()->partsForAccount(account).accessToken;
    string url = MicrosoftGraphBaseURL(account) + "/messages/" + graphUrlEncode(graphId) + "/$value";
    CURL * request = CreateMicrosoftGraphRequest(url, "GET", token);
    string raw = PerformRequest(request);
    CleanupCurlRequest(request);
    Data * data = Data::dataWithBytes(raw.c_str(), (unsigned int)raw.size());
    MessageParser * parser = MessageParser::messageParserWithData(data);
    if (!parser) throw SyncException("invalid-graph-message", "Microsoft Graph returned invalid MIME content.", true);
    processor->retrievedMessageBody(message, parser);
}

vector<shared_ptr<Folder>> SyncWorker::syncSmarterMailFolders()
{
    logger->info("Syncing SmarterMail API folder list...");
    SmarterMailClient client(account);
    vector<json> remoteFolders = client.folders();
    vector<shared_ptr<Folder>> result;
    MailStoreTransaction transaction(store, "syncSmarterMailFolders");
    for (const auto & remote : remoteFolders) {
        string path = smString(remote, {"path", "name", "folder"});
        if (path.empty()) continue;
        string localId = MailUtils::idForFolder(account->id(), "smartermail:" + path);
        auto local = store->find<Folder>(Query().equal("id", localId));
        if (!local) local = make_shared<Folder>(localId, account->id(), 0);
        local->setPath(path);
        local->setRole(smFolderRole(path));
        local->localStatus()["smarterMailPath"] = path;
        const unsigned int remoteTotal = remote.value("totalMessages", remote.value("totalCount", 0));
        local->localStatus()["remoteTotal"] = remoteTotal;
        if (!local->localStatus().count("lastSmarterMailScan")) {
            local->localStatus()["total"] = remoteTotal;
        }
        local->localStatus()["unread"] = remote.value("unread", remote.value("unreadCount", 0));
        local->localStatus()[LS_BUSY] = false;
        store->save(local.get());
        result.push_back(local);
    }
    transaction.commit();
    return result;
}

// The server refused this folder, as opposed to being unreachable or overloaded.
static bool isSmarterMailFolderProblem(const SyncException & ex) {
    return ex.key == "smartermail-access-denied" || ex.key == "smartermail-api-failure" ||
        ex.key == "smartermail-http-400" || ex.key == "smartermail-http-404";
}

bool SyncWorker::syncSmarterMailMessages()
{
    if (iterationsSinceLaunch == 0) restoreUnlinkedLocalDrafts();
    SmarterMailClient client(account);
    // Incremental passes only notice changes that alter a folder's count. Walk
    // everything periodically to pick up flag changes on older mail.
    const bool deepScan = iterationsSinceLaunch > 0 && iterationsSinceLaunch % 30 == 0;
    for (auto & folder : syncSmarterMailFolders()) {
        try {
            syncSmarterMailFolder(client, *folder, deepScan);
        } catch (const SyncException & ex) {
            if (!isSmarterMailFolderProblem(ex)) throw;
            logger->warn("SmarterMail could not list {} ({}); continuing with other folders", folder->path(), ex.key);
        }
    }
    // Every folder has had a chance to claim what the previous pass unlinked.
    unlinkPhase = unlinkPhase == 1 ? 2 : 1;
    processor->deleteMessagesStillUnlinkedFromPhase(unlinkPhase);
    iterationsSinceLaunch += 1;
    hydrateSmarterMailMessages();
    logger->info("SmarterMail API sync loop complete.");
    return false;
}

void SyncWorker::syncSmarterMailFolder(SmarterMailClient & client, Folder & folder, bool deepScan)
{
    const unsigned int pageSize = 200;
    const unsigned int maxPages = 1000;
    const string path = folder.path();
    const time_t startedAt = time(0);
    json before = folder.localStatus();
    json & status = folder.localStatus();
    const bool scanEverything = deepScan || !status.count("lastSmarterMailScan") ||
        status.value("smConfirmScan", false) || status.value("smConfirmUnlink", false);
    // Some servers count rows they never list, and duplicates can share one local
    // row. Remember what the last full scan ended with so that a lasting
    // difference doesn't look like a change on every pass.
    const int unlisted = status.value("smUnlisted", 0);
    const int64_t countGap = status.value("smCountGap", (int64_t)0);
    const auto cachedCount = [&]() {
        SQLite::Statement cached(store->db(), "SELECT COUNT(DISTINCT remoteUID) FROM Message WHERE accountId = ? "
            "AND remoteFolderId = ? AND remoteUID BETWEEN 1 AND 4294967290");
        cached.bind(1, account->id());
        cached.bind(2, folder.id());
        cached.executeStep();
        return (int64_t)cached.getColumn(0).getInt64();
    };

    set<uint32_t> seen;
    unsigned int skip = 0, total = 0, settling = 0;
    bool hasTotal = false, complete = false, countsAgree = false;
    for (unsigned int pageNumber = 0; pageNumber < maxPages; ++pageNumber) {
        const SmarterMailPage page = client.messages(path, skip, pageSize);
        const size_t previouslySeen = seen.size();
        settling += applySmarterMailRows(page.messages, folder, startedAt, seen);
        skip += (unsigned int)page.messages.size();
        hasTotal = page.hasTotalCount;
        total = hasTotal ? page.totalCount : status.value("remoteTotal", 0u);

        const bool unexpectedlyEmpty = skip == 0 && status.value("remoteTotal", 0u) > 0;
        complete = !unexpectedlyEmpty && (hasTotal ? skip >= total : page.messages.size() < pageSize);
        countsAgree = cachedCount() + settling + countGap == (int64_t)total;

        if (complete || page.messages.empty()) break;
        if (seen.size() == previouslySeen) {
            logger->warn("SmarterMail repeated a page of {} at offset {}; stopping this scan", path, skip);
            break;
        }
        // The newest mail is applied. Keep reading only while the cache and the
        // server disagree about how much mail is here.
        if (!scanEverything && countsAgree) break;
    }

    if (complete) {
        // Mail arriving or leaving mid-scan shifts later pages and hides rows.
        // Only a scan that accounts for every row can prove something is gone.
        const int shortfall = hasTotal ? (int)total - (int)seen.size() : 0;
        const bool accounted = shortfall == unlisted;
        if (accounted) unlinkMissingSmarterMailMessages(folder, startedAt, seen);
        status["smConfirmScan"] = !accounted;
        status["smUnlisted"] = shortfall;
        status["smCountGap"] = (int64_t)total - cachedCount() - settling;
        status["lastSmarterMailScan"] = startedAt;
    } else if (countsAgree) {
        status["lastSmarterMailScan"] = startedAt;
    }
    if (complete || countsAgree) releaseExpiredSmarterMailMoves(folder);
    status["total"] = total;
    status[LS_BUSY] = false;
    store->saveFolderStatus(&folder, before);
}

unsigned int SyncWorker::applySmarterMailRows(const vector<json> & rows, Folder & folder, time_t startedAt,
                                              set<uint32_t> & seen)
{
    // allocated mailcore objects freed when `pool` is removed from the stack
    AutoreleasePool pool;
    const string path = folder.path();
    unsigned int settling = 0;
    // Moves without a returned destination UID keep their original local row,
    // described by smPendingMove. Load them after the listing so that a move
    // accepted during this pass is recognized instead of added a second time.
    auto pendingMoves = store->findAll<Message>(Query().equal("accountId", account->id())
        .equal("remoteUID", (double)MoveResult::pendingMoveUID));

    for (const auto & remote : rows) {
        const uint32_t uid = smUID(remote);
        if (!MoveResult::isServerUID(uid) || !seen.insert(uid).second) continue;

        auto local = store->find<Message>(Query().equal("accountId", account->id())
            .equal("remoteFolderId", folder.id()).equal("remoteUID", (double)uid));
        if (!local) {
            auto match = find_if(pendingMoves.begin(), pendingMoves.end(), [&](const shared_ptr<Message> & pending) {
                const auto & move = pending->_data["smPendingMove"];
                return move.is_object() && move.value("sourceFolder", "") == path && move.value("sourceUid", 0u) == uid;
            });
            if (match != pendingMoves.end()) {
                const time_t acceptedAt = (*match)->_data["smPendingMove"].value("acceptedAt", (int64_t)0);
                if (MoveResult::sourceMayStillBeStale(acceptedAt, time(0))) {
                    logger->info("Deferring stale SmarterMail source UID {} in {} while its move settles", uid, path);
                    ++settling;
                    continue;
                }
                logger->warn("SmarterMail still lists UID {} in {} after accepting its move; restoring it", uid, path);
            } else {
                const auto isDestination = [&](const shared_ptr<Message> & pending) {
                    return pending->remoteFolderId() == folder.id() &&
                        MoveResult::matches(remote, SmarterMailCompose::identity(*pending));
                };
                match = find_if(pendingMoves.begin(), pendingMoves.end(), isDestination);
                // Identical mail can't be told apart here. List it normally.
                if (match != pendingMoves.end() && find_if(next(match), pendingMoves.end(), isDestination) != pendingMoves.end()) {
                    match = pendingMoves.end();
                }
            }
            if (match != pendingMoves.end()) {
                local = *match;
                pendingMoves.erase(match);
                if (!local->refreshMutableState(store) || local->remoteUID() != MoveResult::pendingMoveUID) continue;
                local->_data.erase("smPendingMove");
                local->setRemoteFolder(&folder);
                local->setRemoteUID(uid);
                // A newer local change owns the visible folder until it is sent.
                const bool hasLocalChanges = local->syncUnsavedChanges() > 0;
                if (!hasLocalChanges) {
                    local->setClientFolder(&folder);
                    local->setSyncedAt(0);
                }
                store->save(local.get());
                logger->info("Reconciled SmarterMail move to UID {} in {}", uid, path);
            }
        }
        // The user changed this message and the server hasn't heard yet.
        if (local && local->syncedAt() > startedAt) continue;

        IMAPMessage * value = smMessage(remote, path);
        value->autorelease();
        // Header enrichment must not change an existing local identity.
        if (local) processor->updateMessage(local.get(), value, folder, startedAt);
        else local = processor->insertFallbackToUpdateMessage(value, folder, startedAt);
        const json saved = local->_data;
        const auto previousRecipients = smRecipientCount(local.get());
        fillSmRecipients(local.get(), value->header());
        const string preview = smString(remote, {"preview", "shortPreview", "previewText", "messagePreview"});
        if (!preview.empty()) local->setSnippet(smSnippet(preview));
        // The list response is the cheap, server-provided signal that
        // a full RFC822 body will be needed to retain files and inline
        // Content-ID images. Older local bodies were synthesized from
        // text-only detail responses, so mark only attachment-bearing
        // messages for the bounded repair pass below.
        const bool hasAttachments = smBool(remote, {"hasAttachments", "hasAttachment"}) ||
            (remote.count("attachments") && remote["attachments"].is_array() && !remote["attachments"].empty());
        local->_data["smHasAttachments"] = hasAttachments;
        for (const auto & key : {"size", "messageSize"}) {
            if (remote.contains(key) && remote[key].is_number() && remote[key].get<int64_t>() > 0) {
                local->_data["size"] = remote[key].get<int64_t>();
                break;
            }
        }
        if (!hasAttachments) local->_data["smAttachmentHydratedV1"] = true;
        // Most rows are unchanged. Rewriting them would republish every listed
        // message to the app on each pass.
        if (local->_data != saved) store->save(local.get());
        if (smRecipientCount(local.get()) > previousRecipients) {
            processor->indexRecoveredMessageRecipients(local.get());
        }
    }
    return settling;
}

void SyncWorker::unlinkMissingSmarterMailMessages(Folder & folder, time_t startedAt, const set<uint32_t> & seen)
{
    // UID zero is a draft that exists only on this computer. The server never
    // lists it, so its absence says nothing.
    SQLite::Statement cached(store->db(), "SELECT id, remoteUID FROM Message WHERE accountId = ? "
        "AND remoteFolderId = ? AND remoteUID BETWEEN 1 AND 4294967290");
    cached.bind(1, account->id());
    cached.bind(2, folder.id());
    vector<string> missing;
    size_t count = 0;
    while (cached.executeStep()) {
        ++count;
        if (!seen.count(cached.getColumn(1).getUInt())) missing.push_back(cached.getColumn(0).getString());
    }
    cached.reset();

    // A folder can look empty while the server rebuilds its index. Require a
    // second scan to agree before dropping most of a folder.
    json & status = folder.localStatus();
    const bool suspicious = missing.size() > 50 && missing.size() * 2 > count;
    const bool confirmed = status.value("smConfirmUnlink", false);
    status["smConfirmUnlink"] = suspicious && !confirmed;
    if (suspicious && !confirmed) {
        logger->warn("SmarterMail no longer lists {} of {} messages in {}; checking again before removing them",
            missing.size(), count, folder.path());
        return;
    }

    vector<string> unlink;
    for (const auto & message : store->findLargeSet<Message>("id", missing)) {
        // Moved or changed here since the scan began; the next one will decide.
        if (message->remoteFolderId() != folder.id() || message->syncedAt() > startedAt) continue;
        unlink.push_back(message->id());
    }
    for (auto chunk : MailUtils::chunksOfVector(unlink, 200)) {
        processor->unlinkMessagesMatchingQuery(Query().equal("id", chunk), unlinkPhase);
    }
}

void SyncWorker::releaseExpiredSmarterMailMoves(Folder & folder)
{
    auto pendingMoves = store->findAll<Message>(Query().equal("accountId", account->id())
        .equal("remoteFolderId", folder.id()).equal("remoteUID", (double)MoveResult::pendingMoveUID));
    for (auto & pending : pendingMoves) {
        const auto & move = pending->_data["smPendingMove"];
        const time_t acceptedAt = move.is_object() ? move.value("acceptedAt", (int64_t)0) : 0;
        if (pending->syncUnsavedChanges() > 0 || time(0) - acceptedAt < MoveResult::pendingMoveExpirySeconds) continue;
        logger->info("Releasing SmarterMail move stand-in {} in {}", pending->id(), folder.path());
        pending->_data.erase("smPendingMove");
        pending->setRemoteUID(UINT32_MAX - unlinkPhase);
        store->save(pending.get());
    }
}

void SyncWorker::restoreUnlinkedLocalDrafts()
{
    // Versions through 1.23.116 unlinked drafts that had never been uploaded and
    // deleted them on a later scan. Reclaim any that are still waiting.
    for (auto & draft : store->findAll<Message>(Query().equal("accountId", account->id()).equal("draft", 1))) {
        if (draft->remoteUID() == 0 || MoveResult::isServerUID(draft->remoteUID())) continue;
        if (draft->id() != MailUtils::idForDraftHeaderMessageId(account->id(), draft->headerMessageId())) continue;
        logger->info("Restoring local draft {}", draft->id());
        draft->setRemoteUID(0);
        store->save(draft.get());
    }
}

void SyncWorker::hydrateSmarterMailMessages()
{
    // A small, serial background budget fills unopened messages without putting
    // body requests on the interactive worker or fetching an entire mailbox.
    // Attempts persist across restarts, and each one doubles the wait before the
    // next, so messages that can't be completed don't starve older mail. Stop
    // the batch on server/transport errors.
    SQLite::Statement pending(store->db(),
        "SELECT Message.* FROM Message WHERE accountId = ? AND remoteUID > 0 AND remoteUID < 4294967291 "
        "AND (COALESCE(json_extract(data, '$.smThreadHydratedV2'), 0) = 0 "
        "OR (COALESCE(json_extract(data, '$.smHasAttachments'), 0) = 1 "
        "AND COALESCE(json_extract(data, '$.smAttachmentHydratedV1'), 0) = 0)) "
        "AND COALESCE(json_extract(data, '$.smHydrateAttempt'), 0) < "
        "? - (900 << MIN(COALESCE(json_extract(data, '$.smHydrateTries'), 0), 12)) "
        "ORDER BY date DESC, COALESCE(json_extract(data, '$.smHydrateAttempt'), 0) LIMIT 3");
    pending.bind(1, account->id());
    pending.bind(2, (double)time(0));
    vector<shared_ptr<Message>> hydrate;
    while (pending.executeStep()) hydrate.push_back(make_shared<Message>(pending));
    pending.reset();
    const auto hydrationStart = chrono::steady_clock::now();
    for (auto & message : hydrate) {
        if (chrono::steady_clock::now() - hydrationStart > chrono::seconds(5)) break;
        if (!message->refreshMutableState(store)) continue;
        message->_data["smHydrateAttempt"] = time(0);
        message->_data["smHydrateTries"] = message->_data.value("smHydrateTries", 0) + 1;
        store->save(message.get());
        try {
            syncSmarterMailMessageBody(message.get(), true);
        } catch (const SyncException & ex) {
            logger->warn("Pausing SmarterMail background hydration after a request failure ({})", ex.key);
            break;
        }
    }
}

void SyncWorker::syncSmarterMailMessageBody(Message * message, bool background)
{
    const string path = message->remoteFolder().value("path", "");
    if (message->remoteUID() == 0 || path.empty()) return;
    SmarterMailClient client(account);
    uint32_t uid = message->remoteUID();
    if (!MoveResult::isServerUID(uid)) {
        // Opened right after it was moved. The sync worker records the new UID;
        // this request only needs to know it.
        uid = client.findMovedMessageUIDs(path, {SmarterMailCompose::identity(*message)}).front();
        if (!uid) return;
    }
    // Requests below can take seconds, and the user may read, move or delete the
    // message meanwhile. Save what was downloaded without undoing that.
    const auto keepNewerChanges = [&]() {
        if (!message->refreshMutableState(store))
            throw SyncException("smartermail-message-removed", "The message was removed while it was loading.", true);
    };
    const auto startedAt = chrono::steady_clock::now();
    // Persist the attempt before fetching so malformed cached HTML has a
    // bounded retry cadence even when the provider request fails.
    keepNewerChanges();
    message->_data["smHtmlRepairAttempt"] = time(0);
    store->save(message);
    SmarterMailMessageBody body = client.messageBody(path, uid);
    string fetchedRecipientHeaders;
    bool requestedRawMime = false;
    auto loadRawMime = [&]() {
        requestedRawMime = true;
        string raw = client.rawMessage(path, uid);
        if (fetchedRecipientHeaders.empty()) fetchedRecipientHeaders = SmarterMailHeaders::recipientMime(raw);
        return raw;
    };
    const bool hasAttachments = body.hasAttachments || message->_data.value("smHasAttachments", false);
    bool attachmentMimeLoaded = !hasAttachments;
    bool usedRawMime = false;
    if (SmarterMailRawMessage::hasBlockedRemoteImages(body.mime)) {
        // Persist before the recovery request so a failed read cannot cause
        // repeated downloads every time the conversation is opened.
        keepNewerChanges();
        message->_data["smImageRepairAttempt"] = time(0);
        store->save(message);
        try {
            const string original = loadRawMime();
            if (SmarterMailRawMessage::isOriginalDisplayMime(original)) {
                body.mime = original;
                usedRawMime = true;
            }
        } catch (const SyncException &) {
            // Keep readable HTML when original-source recovery is unavailable.
            // Opening again after the repair cooldown can retry.
        }
    }
    if (body.mime.empty()) {
        // Raw RFC822 is a compatibility fallback only. Running it beside or
        // after a valid structured response makes SmarterMail serialize extra
        // work and has returned a lone closing MIME delimiter on this server.
        body.mime = loadRawMime();
        usedRawMime = true;
    }
    auto parseAndStore = [&](const string & mime) {
        Data * data = Data::dataWithBytes(mime.data(), (unsigned int)mime.size());
        MessageParser * parsed = MessageParser::messageParserWithData(data);
        if (!parsed) throw SyncException("invalid-smartermail-message", "SmarterMail returned invalid MIME content.", true);
        const bool stored = processor->retrievedMessageBody(message, parsed, [&client](const string & html) {
            return client.materializeInlineImageUrls(html);
        });
        return make_pair(parsed, stored);
    };
    auto parsedBody = parseAndStore(body.mime);
    MessageParser * parser = parsedBody.first;
    bool bodyStored = parsedBody.second;
    if (!bodyStored && !body.structuredMime.empty() && body.mime != body.structuredMime) {
        // The raw endpoint can return a complete-looking MIME envelope whose
        // renderer yields only its final delimiter. Image recovery must not
        // discard the readable structured body or its conversation headers.
        logger->warn("SmarterMail original MIME could not render for UID {}; keeping structured body",
            uid);
        body.mime = body.structuredMime;
        usedRawMime = false;
        parsedBody = parseAndStore(body.mime);
        parser = parsedBody.first;
        bodyStored = parsedBody.second;
    }
    if (!bodyStored && !usedRawMime) {
        // The structured endpoint sometimes supplies only a closing MIME
        // boundary. Its raw route contains the real multipart body, but is
        // intentionally reserved for this malformed-body fallback.
        const string raw = loadRawMime();
        if (!raw.empty()) {
            usedRawMime = true;
            parsedBody = parseAndStore(raw);
            parser = parsedBody.first;
            bodyStored = parsedBody.second;
        }
    }
    if (!bodyStored) {
        keepNewerChanges();
        message->_data["smAttachmentHydratedV1"] = false;
        store->save(message);
        logger->warn("SmarterMail invalid body response for UID {}: {}",
            uid, body.responseShape);
        throw SyncException("smartermail-invalid-body", "SmarterMail returned an invalid message body.", true);
    }
    if (hasAttachments && !body.attachments.empty()) {
        // SmarterMail's structured response already supplies stable attachment
        // metadata and authenticated download links. Materialize those files
        // directly instead of requiring the server's unreliable raw-MIME
        // endpoint. Bound both count and aggregate bytes for large messages.
        vector<File> files;
        bool allAttachmentsLoaded = body.attachments.size() <= 32;
        size_t totalBytes = 0;
        const size_t attachmentCount = min<size_t>(body.attachments.size(), 32);
        for (size_t index = 0; index < attachmentCount; ++index) {
            const auto & descriptor = body.attachments[index];
            try {
                const string bytes = client.attachmentBytes(descriptor, path, uid, index);
                totalBytes += bytes.size();
                if (totalBytes > 100ULL * 1024 * 1024) {
                    allAttachmentsLoaded = false;
                    break;
                }
                string filename = "attachment";
                for (const char * key : {"filename", "fileName", "name"}) {
                    if (descriptor.count(key) && descriptor[key].is_string() && !descriptor[key].get<string>().empty()) {
                        filename = descriptor[key].get<string>();
                        break;
                    }
                }
                Data * data = Data::dataWithBytes(bytes.data(), (unsigned int)bytes.size());
                Attachment * attachment = Attachment::attachmentWithData(AS_MCSTR(filename), data);
                string partId = to_string(index);
                for (const char * key : {"partID", "partId", "index"}) {
                    if (!descriptor.count(key)) continue;
                    try {
                        partId = descriptor[key].is_string()
                            ? descriptor[key].get<string>()
                            : to_string(descriptor[key].get<uint64_t>());
                        break;
                    } catch (...) {}
                }
                attachment->setPartID(AS_MCSTR(partId));
                for (const char * key : {"contentType", "mimeType"}) {
                    if (descriptor.count(key) && descriptor[key].is_string() &&
                        descriptor[key].get<string>().find('/') != string::npos) {
                        attachment->setMimeType(AS_MCSTR(descriptor[key].get<string>()));
                        break;
                    }
                }
                bool isInline = false;
                for (const char * key : {"isInline", "inline", "isEmbedded"}) {
                    if (descriptor.count(key) && descriptor[key].is_boolean() && descriptor[key].get<bool>()) {
                        isInline = true;
                        break;
                    }
                }
                if (isInline) {
                    attachment->setInlineAttachment(true);
                    for (const char * key : {"contentId", "contentID", "cid", "contentIdentifier"}) {
                        if (descriptor.count(key) && descriptor[key].is_string() && !descriptor[key].get<string>().empty()) {
                            attachment->setContentID(AS_MCSTR(descriptor[key].get<string>()));
                            break;
                        }
                    }
                }
                File file(message, attachment);
                if (!processor->retrievedFileData(&file, data)) {
                    allAttachmentsLoaded = false;
                    continue;
                }
                files.push_back(file);
            } catch (SyncException & ex) {
                allAttachmentsLoaded = false;
                logger->warn("SmarterMail attachment {} unavailable for UID {}: {}",
                    index, uid, ex.toJSON().dump());
            }
        }
        if (!files.empty()) {
            MailStoreTransaction transaction{store, "smarterMailStructuredAttachments"};
            for (auto & file : files) {
                try { store->save(&file); }
                catch (SQLite::Exception &) {
                    logger->info("SmarterMail attachment file {} already exists", file.id());
                }
            }
            keepNewerChanges();
            message->setFiles(files);
            store->save(message);
            transaction.commit();
        }
        attachmentMimeLoaded = allAttachmentsLoaded && files.size() == body.attachments.size();
    }
    if (hasAttachments && body.attachments.empty() && !usedRawMime) {
        // The structured response is the authoritative, fast display body and
        // has already been committed above. Attachment MIME is an optional
        // enhancement: a malformed raw-content response must never replace a
        // valid body or leave the reading pane spinning.
        try {
            const string raw = loadRawMime();
            if (!raw.empty()) {
                auto rawBody = parseAndStore(raw);
                if (rawBody.second) {
                    body.mime = raw;
                    parser = rawBody.first;
                    attachmentMimeLoaded = true;
                    usedRawMime = true;
                } else {
                    logger->warn("SmarterMail attachment MIME was malformed for UID {}; keeping structured body",
                        uid);
                }
            }
        } catch (SyncException & ex) {
            // Keep the successfully stored body and leave the hydration marker
            // unset so a later bounded pass may recover the attachment parts.
            logger->warn("SmarterMail attachment MIME unavailable for UID {}; keeping structured body: {}",
                uid, ex.toJSON().dump());
        }
    }
    auto header = parser->header();
    if (!body.structuredMime.empty() && body.mime != body.structuredMime) {
        auto structuredParser = MessageParser::messageParserWithData(Data::dataWithBytes(
            body.structuredMime.data(), (unsigned int)body.structuredMime.size()));
        if (structuredParser) {
            auto structuredHeader = structuredParser->header();
            // Raw display recovery may lose RFC references even when it renders.
            // Retain the identity evidence supplied by the structured response.
            if (!structuredHeader->isMessageIDAutoGenerated() &&
                (header->isMessageIDAutoGenerated() ||
                 ((!header->references() || header->references()->count() == 0) &&
                  structuredHeader->references() && structuredHeader->references()->count() > 0))) {
                header = structuredHeader;
            }
        }
    }
    string subject = message->subject();
    transform(subject.begin(), subject.end(), subject.begin(), ::tolower);
    const bool replyWithoutReferences = subject.find("re:") == 0 &&
        (!header->references() || header->references()->count() == 0);
    const bool missingHeaders = header->isMessageIDAutoGenerated() || replyWithoutReferences;
    // Never add compatibility probes to the click-to-body critical path. Older
    // servers omit RFC headers from structured detail; heal those in background.
    if (background && missingHeaders && !body.mime.empty() && !usedRawMime) {
        const string raw = loadRawMime();
        if (!raw.empty()) {
            auto rawParser = MessageParser::messageParserWithData(Data::dataWithBytes(raw.data(), (unsigned int)raw.size()));
            if (rawParser && !rawParser->header()->isMessageIDAutoGenerated()) header = rawParser->header();
        }
    }
    string parentId = message->_data.value("smReplyParentId", string());
    string owner = body.replyOwner, expectedOwner = account->emailAddress();
    transform(owner.begin(), owner.end(), owner.begin(), ::tolower);
    transform(expectedOwner.begin(), expectedOwner.end(), expectedOwner.begin(), ::tolower);
    if (body.replyUid && !body.replyFolder.empty() && (owner.empty() || owner == expectedOwner)) {
        auto folder = store->find<Folder>(Query().equal("accountId", account->id()).equal("path", body.replyFolder));
        if (folder) {
            auto parent = store->find<Message>(Query().equal("accountId", account->id())
                .equal("remoteFolderId", folder->id()).equal("remoteUID", (double)body.replyUid));
            if (parent && parent->id() != message->id()) parentId = parent->id();
        }
    }
    const auto previousRecipients = smRecipientCount(message);
    fillSmRecipients(message, parser->header());
    fillSmRecipients(message, body.recipientHeaders);
    fillSmRecipients(message, body.rawRecipientHeaders);
    fillSmRecipients(message, fetchedRecipientHeaders);
    if (body.recipientFields.is_object()) {
        if (message->to().empty()) {
            fillSmRecipients(message->to(), smAddresses(body.recipientFields.value("to", json())));
            if (message->to().empty()) {
                fillSmRecipients(message->to(), smAddresses(body.recipientFields.value("toEmail", json())));
            }
        }
        if (message->cc().empty()) fillSmRecipients(message->cc(), smAddresses(body.recipientFields.value("cc", json())));
        if (message->bcc().empty()) fillSmRecipients(message->bcc(), smAddresses(body.recipientFields.value("bcc", json())));
    }
    // Older Sent Items can have a complete cached body but no recipient metadata.
    // Consult the original headers only when the detail response has none.
    if (!requestedRawMime && smFolderRole(path) == "sent" && smRecipientCount(message) == 0) {
        try {
            loadRawMime();
            fillSmRecipients(message, fetchedRecipientHeaders);
        } catch (const SyncException &) {
            logger->warn("SmarterMail recipient headers unavailable for UID {}", uid);
        }
    }
    keepNewerChanges();
    processor->repairSmarterMailThread(message, header, parentId);
    message->_data["smHydratedV1"] = background || !missingHeaders;
    message->_data["smAttachmentHydratedV1"] = attachmentMimeLoaded;
    // V1 marked any attempted background recovery successful, even if the raw
    // endpoint returned no references. V2 keeps those rows eligible for bounded
    // retries and upgrades existing caches without rebuilding/downloading all mail.
    message->_data["smThreadHydratedV2"] = !parentId.empty() ||
        (!header->isMessageIDAutoGenerated() && (subject.find("re:") != 0 ||
            (header->references() && header->references()->count() > 0)));
    logger->info("SmarterMail thread recovery UID {}: references={}, parent-pointer={}, complete={}",
        uid, header->references() ? header->references()->count() : 0,
        !parentId.empty(), message->_data["smThreadHydratedV2"].get<bool>());
    store->save(message);
    if (smRecipientCount(message) > previousRecipients) {
        processor->indexRecoveredMessageRecipients(message);
    }
    const auto elapsed = chrono::duration_cast<chrono::milliseconds>(
        chrono::steady_clock::now() - startedAt).count();
    logger->info("Loaded SmarterMail message body for UID {} in {} ms",
                 uid, elapsed);
}

vector<shared_ptr<Folder>> SyncWorker::syncFoldersAndLabels()
{
    // allocated mailcore objects freed when `pool` is removed from the stack
    AutoreleasePool pool;
    if (account->usesSmarterMailAPI()) return syncSmarterMailFolders();
    if (account->usesMicrosoftGraph()) return syncMicrosoftGraphFolders();

    string containerFolderPath = account->containerFolder();
    vector<string> containerFolderComponents;

    if (containerFolderPath == "" || containerFolderPath == SUMMERMAIL_FOLDER_PREFIX_V2) {
      logger->info("Syncing folder list...");
      containerFolderComponents.push_back(SUMMERMAIL_FOLDER_PREFIX_V2);
    } else {
      logger->info("Syncing folder list on custom container folder {} ...", containerFolderPath);

      std::stringstream data(containerFolderPath);
      std::string folder;
      while(std::getline(data, folder, '/'))
      {
        containerFolderComponents.push_back(folder);
      }
    }

    ErrorCode err = ErrorCode::ErrorNone;
    Array * remoteFolders = session.fetchAllFolders(&err);
    if (err) {
        throw SyncException(err, "syncFoldersAndLabels - fetchAllFolders");
    }

    string mainPrefix = MailUtils::namespacePrefixOrBlank(&session);
    bool ensuredRoot = false;
    
    // create required SummerMail folders if they don't exist
    // TODO: Consolidate this into role association code below, and make it
    // use the same business logic as creating / updating folders from tasks.
    // Accounts with create_helper_folders=false (e.g. O365 shared mailboxes, where
    // any folder we create is visible to every member of the mailbox) are skipped;
    // features depending on these folders (snooze) are unavailable there.
    vector<string> summermailFolders{};
    if (account->createHelperFolders()) {
        summermailFolders.push_back("Snoozed");
    }

    for (string summermailFolder : summermailFolders) {
        string summermailRole = summermailFolder;
        transform(summermailRole.begin(), summermailRole.end(), summermailRole.begin(), ::tolower);

        bool exists = false;
        for (int ii = ((int)remoteFolders->count()) - 1; ii >= 0; ii--) {
            IMAPFolder * remote = (IMAPFolder *)remoteFolders->objectAtIndex(ii);
            string remoteRole = MailUtils::roleForFolder(containerFolderPath, mainPrefix, remote);
            if (remoteRole == summermailRole) {
                exists = true;
                break;
            }
        }
        if (!exists) {
            if (!ensuredRoot) {
                ensureRootSummerMailFolder(containerFolderComponents, remoteFolders);
                ensuredRoot = true;
            }
            
            auto components = Array::array();
            for (string containerFolderComponent : containerFolderComponents) {
              components->addObject(AS_MCSTR(containerFolderComponent));
            }
            components->addObject(AS_MCSTR(summermailFolder));
            String * desiredPath = session.defaultNamespace()->pathForComponents(components);
            session.createFolder(desiredPath, &err);
            if (err) {
                logger->error("Could not create required SummerMail folder: {}. {}", desiredPath->UTF8Characters(), ErrorCodeToTypeMap[err]);
                continue;
            }
            logger->error("Created required SummerMail folder: {}.", desiredPath->UTF8Characters());
            IMAPFolder * fake = new IMAPFolder();
            fake->autorelease();
            fake->setPath(desiredPath);
            fake->setDelimiter(session.defaultNamespace()->mainDelimiter());
            remoteFolders->addObject(fake);
        }
    }
    
    // sync with the local store
    vector<shared_ptr<Folder>> foldersToSync{};

    {
        // Phase 1: Read local state and compute diff OUTSIDE the transaction
        // to minimize write-lock hold time on the shared SQLite database.
        Query q = Query().equal("accountId", account->id());
        bool isGmail = session.storedCapabilities()->containsIndex(IMAPCapabilityGmail);
        auto unusedLocalFolders = store->findAllMap<Folder>(q, "id");
        auto unusedLocalLabels = store->findAllMap<Label>(q, "id");
        map<string, shared_ptr<Folder>> allFoundCategories {};
        set<string> labelIds {}; // track which IDs are labels vs folders

        // New folders/labels to INSERT (version == 0, no stale data risk)
        vector<shared_ptr<Folder>> toCreate {};
        // Role assignments for existing folders (reload fresh inside transaction)
        struct RoleUpdate { string id; string role; };
        vector<RoleUpdate> roleUpdates {};

        // Eliminate unselectable folders
        for (int ii = ((int)remoteFolders->count()) - 1; ii >= 0; ii--) {
            IMAPFolder * remote = (IMAPFolder *)remoteFolders->objectAtIndex(ii);
            if (remote->flags() & IMAPFolderFlagNoSelect) {
                remoteFolders->removeObjectAtIndex(ii);
                continue;
            }
        }

        // Find / create local folders and labels to match the remote ones
        // Note: We don't assign roles, just create the objects here.
        for (unsigned int ii = 0; ii < remoteFolders->count(); ii++) {
            IMAPFolder * remote = (IMAPFolder *)remoteFolders->objectAtIndex(ii);
            string remoteId = MailUtils::idForFolder(account->id(), string(remote->path()->UTF8Characters()));
            string remotePath = remote->path()->UTF8Characters();

            bool isLabel = false;
            if (isGmail) {
                IMAPFolderFlag remoteFlags = remote->flags();
                isLabel = !(remoteFlags & IMAPFolderFlagAll) && !(remoteFlags & IMAPFolderFlagSpam) && !(remoteFlags & IMAPFolderFlagTrash);
            }

            shared_ptr<Folder> local;

            if (isLabel) {
                labelIds.insert(remoteId);
                // Treat as a label
                if (unusedLocalLabels.count(remoteId) > 0) {
                    local = unusedLocalLabels[remoteId];
                    unusedLocalLabels.erase(remoteId);
                } else {
                    local = make_shared<Label>(remoteId, account->id(), 0);
                    local->setPath(remotePath);
                    toCreate.push_back(local);
                }

            } else {
                // Treat as a folder
                if (unusedLocalFolders.count(remoteId) > 0) {
                    local = unusedLocalFolders[remoteId];
                    unusedLocalFolders.erase(remoteId);
                } else {
                    local = make_shared<Folder>(remoteId, account->id(), 0);
                    local->setPath(remotePath);
                    toCreate.push_back(local);
                }
                foldersToSync.push_back(local);
            }

            allFoundCategories[remoteId] = local;
        }

        for (auto role : MailUtils::roles()) {
            bool found = false;

            // If the role is already assigned, skip
            for (auto it : allFoundCategories) {
                if (it.second->role() == role) {
                    found = true;
                    break;
                }
            }
            if (found) {
                continue;
            }

            // find a folder that matches the flags
            for (unsigned int ii = 0; ii < remoteFolders->count(); ii++) {
                IMAPFolder * remote = (IMAPFolder *)remoteFolders->objectAtIndex(ii);
                string cr = MailUtils::roleForFolderViaFlags(mainPrefix, remote);
                if (cr != role) {
                    continue;
                }
                string remoteId = MailUtils::idForFolder(account->id(), string(remote->path()->UTF8Characters()));
                if (!allFoundCategories.count(remoteId)) {
                    logger->warn("-X found folder for role, couldn't find local object for {}", role);
                    continue;
                }
                auto & cat = allFoundCategories[remoteId];
                cat->setRole(role);
                // If this is a newly created item, role is already set on the in-memory object.
                // For existing items, record the update to reload fresh inside the transaction.
                if (cat->version() > 0) {
                    roleUpdates.push_back({remoteId, role});
                }
                found = true;
                break;
            }

            if (found) {
                continue;
            }

            // find a folder that matches the name
            for (unsigned int ii = 0; ii < remoteFolders->count(); ii++) {
                IMAPFolder * remote = (IMAPFolder *)remoteFolders->objectAtIndex(ii);
                string cr = MailUtils::roleForFolderViaPath(containerFolderPath, mainPrefix, remote);
                if (cr != role) {
                    continue;
                }
                string remoteId = MailUtils::idForFolder(account->id(), string(remote->path()->UTF8Characters()));
                if (!allFoundCategories.count(remoteId)) {
                    logger->warn("-X found folder for role, couldn't find local object for {}", role);
                    continue;
                }
                auto & cat = allFoundCategories[remoteId];
                cat->setRole(role);
                if (cat->version() > 0) {
                    roleUpdates.push_back({remoteId, role});
                }
                found = true;
                break;
            }
        }

        // Phase 2: SHORT transaction with only writes.
        // Existing items are reloaded fresh to avoid overwriting concurrent changes.
        MailStoreTransaction transaction{store, "syncFoldersAndLabels"};

        for (auto & item : toCreate) {
            store->save(item.get());
        }
        for (auto & ru : roleUpdates) {
            shared_ptr<Folder> fresh;
            if (labelIds.count(ru.id)) {
                fresh = store->find<Label>(Query().equal("id", ru.id));
            } else {
                fresh = store->find<Folder>(Query().equal("id", ru.id));
            }
            if (fresh) {
                fresh->setRole(ru.role);
                store->save(fresh.get());
            }
        }
        // remove() only needs the id and tableName for DELETE — safe to use stale objects
        for (auto const & item : unusedLocalFolders) {
            store->remove(item.second.get());
        }
        for (auto const & item : unusedLocalLabels) {
            store->remove(item.second.get());
        }
        transaction.commit();
    }

    return foldersToSync;
}

void SyncWorker::syncFolderUIDRange(Folder & folder, Range range, bool heavyInitialRequest, vector<shared_ptr<Message>> * syncedMessages)
{
    std::string remotePath = folder.path();
    
    // Safety check: "0" is not a valid start and causes the server to return only the last item
    if (range.location == 0) {
        range.location = 1;
    }
    // Safety check: force an attributes-only sync of the range if the requested UID range is so
    // large the query might never complete if we ask for it all. We might still need to fetch all the
    // bodies, but we'll cap the number we fetch.
    if (range.length > MAX_FULL_HEADERS_REQUEST_SIZE) {
        heavyInitialRequest = false;
    }

    logger->info("syncFolderUIDRange for {}, UIDs: {} - {}, Heavy: {}", remotePath, range.location, range.location + range.length, heavyInitialRequest);

    AutoreleasePool pool;
    IndexSet * set = IndexSet::indexSetWithRange(range);
    vector<uint32_t> heavyNeededUIDs {};
    IMAPProgress cb;
    ErrorCode err(ErrorCode::ErrorNone);
    String path(AS_MCSTR(remotePath));
    int heavyNeededIdeal = 0;
    
    // Step 1: Fetch the local attributes (unread, starred, etc.)
    // Note: we do this first because the remote fetch may take a long time, and if the data that
    // comes back is already stale, we want to calculate changes (deletes, especially) based on
    // old <> old, not new <> old, since new, freshly downloaded messages will always be missing
    // in the stale server set and will be marked for deletion. Re-downloading is better.
    map<uint32_t, MessageAttributes> local(store->fetchMessagesAttributesInRange(range, folder));

    // Step 2: Fetch the remote attributes (unread, starred, etc.) for the same UID range
    time_t syncDataTimestamp = time(0);
    // Always discover changes with a lightweight FLAGS request first. Full-header requests are
    // performed below in retryable batches so one malformed message cannot reject the entire range.
    auto kind = MailUtils::messagesRequestKindFor(session.storedCapabilities(), false);
    Array * remote = session.fetchMessagesByUID(&path, kind, set, &cb, &err);
    if (err) {
        throw SyncException(err, "syncFolderUIDRange - fetchMessagesByUID");
    }

    clock_t lastSleepClock = clock();

    logger->info("- {}: remote={}, local={}, remoteUID={}", remotePath, remote->count(), local.size(), folder.id());

    for (int ii = ((int)remote->count()) - 1; ii >= 0; ii--) {
        // Never sit in a hard loop inserting things into the database for more than 250ms.
        // This ensures we don't starve another thread waiting for a database connection
        if (((clock() - lastSleepClock) * 4) / CLOCKS_PER_SEC > 1) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            lastSleepClock = clock();
        }
        
        IMAPMessage * remoteMsg = (IMAPMessage *)(remote->objectAtIndex(ii));
        uint32_t remoteUID = remoteMsg->uid();

        // Step 3: Collect messages that are different or not in our local UID set.
        bool inFolder = (local.count(remoteUID) > 0);
        bool same = inFolder && MessageAttributesMatch(local[remoteUID], MessageAttributesForMessage(remoteMsg));

        if (!inFolder || !same) {
            // Step 4: Attempt to insert the new message. If we get unique exceptions,
            // look for the existing message and do an update instead. This happens whenever
            // a message has moved between folders or it's attributes have changed.
            
            // Note: We could prefetch all changedOrMissingIDs and then decide to update/insert,
            // but we can only query for 500 at a time, it /feels/ nasty, and we /could/ always
            // hit the exception anyway since another thread could be IDLEing and retrieving
            // the messages alongside us.
            if (heavyNeededIdeal < MAX_FULL_HEADERS_REQUEST_SIZE) {
                heavyNeededUIDs.push_back(remoteUID);
            }
            heavyNeededIdeal += 1;
        }
        
        local.erase(remoteUID);
    }
    
    if (heavyNeededUIDs.size() > 0) {
        logger->info("- Fetching full headers for {} (of {} needed)", heavyNeededUIDs.size(), heavyNeededIdeal);

        // Note: heavyNeeded could be enormous if the user added a zillion items to a folder, if it's been
        // years since the app was launched, or if a sync bug caused us to delete messages we shouldn't have.
        // (eg the issue with uidnext becoming zero suddenly)
        //
        // We don't re-fetch them all in one request because it could be an impossibly large amount of data.
        // Instead we sync MAX_FULL_HEADERS_REQUEST_SIZE and on the next "deep scan" in 10 minutes, we'll
        // sync X more.
        //
        syncDataTimestamp = time(0);
        auto heavyKind = MailUtils::messagesRequestKindFor(session.storedCapabilities(), true);

        std::function<void(const vector<uint32_t> &)> fetchHeavyBatch;
        fetchHeavyBatch = [&](const vector<uint32_t> & batch) {
            IndexSet * batchSet = IndexSet::indexSet();
            for (uint32_t uid : batch) {
                batchSet->addIndex(uid);
            }

            ErrorCode fetchErr(ErrorCode::ErrorNone);
            Array * batchRemote = session.fetchMessagesByUID(&path, heavyKind, batchSet, &cb, &fetchErr);
            if (fetchErr == ErrorCode::ErrorParse) {
                if (batch.size() == 1) {
                    logger->error("- Could not parse full headers for UID {} in {}; deferring only this message", batch[0], remotePath);
                    return;
                }

                size_t midpoint = batch.size() / 2;
                vector<uint32_t> left(batch.begin(), batch.begin() + midpoint);
                vector<uint32_t> right(batch.begin() + midpoint, batch.end());
                logger->warn("- Full-header fetch failed to parse for {} UIDs in {}; retrying as {} and {}", batch.size(), remotePath, left.size(), right.size());
                fetchHeavyBatch(left);
                fetchHeavyBatch(right);
                return;
            }
            if (fetchErr != ErrorNone) {
                throw SyncException(fetchErr, "syncFolderUIDRange - fetchMessagesByUID (heavy)");
            }

            for (int ii = ((int)batchRemote->count()) - 1; ii >= 0; ii--) {
                IMAPMessage * remoteMsg = (IMAPMessage *)(batchRemote->objectAtIndex(ii));
                auto local = processor->insertFallbackToUpdateMessage(remoteMsg, folder, syncDataTimestamp);
                if (syncedMessages != nullptr) {
                    syncedMessages->push_back(local);
                }
            }
        };

        vector<uint32_t> remainingUIDs = heavyNeededUIDs;
        for (vector<uint32_t> batch : MailUtils::chunksOfVector(remainingUIDs, FULL_HEADERS_BATCH_SIZE)) {
            fetchHeavyBatch(batch);
        }
    }

    // Step 5: Unlink. The messages left in local map are the ones we had in the range,
    // which the server reported were no longer there. Remove their remoteUID.
    // We'll delete them later if they don't appear in another folder during sync.
    if (local.size() > 0) {
        vector<uint32_t> deletedUIDs {};
        for (auto const &ent : local) {
            deletedUIDs.push_back(ent.first);
        }
        for (vector<uint32_t> chunk : MailUtils::chunksOfVector(deletedUIDs, 200)) {
            auto query = Query().equal("remoteFolderId", folder.id()).equal("remoteUID", chunk);
            processor->unlinkMessagesMatchingQuery(query, unlinkPhase);
        }
    }
}

void SyncWorker::syncFolderChangesViaCondstore(Folder & folder, IMAPFolderStatus & remoteStatus, bool mustSyncAll)
{
    // allocated mailcore objects freed when `pool` is removed from the stack
    AutoreleasePool pool;

    uint32_t uidnext = folder.localStatus()[LS_UIDNEXT].get<uint32_t>();
    uint64_t modseq = folder.localStatus()[LS_HIGHESTMODSEQ].get<uint64_t>();
    uint64_t remoteModseq = remoteStatus.highestModSeqValue();
    uint32_t remoteUIDNext = remoteStatus.uidNext();
    time_t syncDataTimestamp = time(0);
    
    logger->info("syncFolderChangesViaCondstore - {}: modseq {} to {}, uidnext {} to {}",
                 folder.path(), modseq, remoteModseq, uidnext, remoteUIDNext);

    if (modseq == remoteModseq && uidnext == remoteUIDNext) {
        return;
    }

    // if the difference between our stored modseq and highestModseq is very large,
    // we can create a request that takes forever to complete and /blocks/ the foreground
    // worker from performing mailbox actions, which is really bad. To bound the request,
    // we ask for changes within the last 25,000 UIDs only. Our intermittent "deep" scan
    // will recover the rest of the changes so it's safe not to ingest them here.
    IndexSet * uids = IndexSet::indexSetWithRange(RangeMake(1, UINT64_MAX));
    if (!mustSyncAll && remoteModseq - modseq > MODSEQ_TRUNCATION_THRESHOLD) {
        uint32_t bottomUID = remoteUIDNext > MODSEQ_TRUNCATION_UID_COUNT ? remoteUIDNext - MODSEQ_TRUNCATION_UID_COUNT : 1;
        uids = IndexSet::indexSetWithRange(RangeMake(bottomUID, UINT64_MAX));
        logger->warn("syncFolderChangesViaCondstore - request limited to {}-*, remaining changes will be detected via deep scan", bottomUID);
    }

    IMAPProgress cb;
    ErrorCode err = ErrorCode::ErrorNone;
    String path(AS_MCSTR(folder.path()));
    
    auto kind = MailUtils::messagesRequestKindFor(session.storedCapabilities(), true);
    IMAPSyncResult * result = session.syncMessagesByUID(&path, kind, uids, modseq, &cb, &err);
    bool flagsOnlyFallback = false;
    bool gmailFlagsFallback = false;

    // A malformed header in a single changed message can make libetpan reject the
    // entire FETCH response. Retrying the same CHANGEDSINCE request without headers
    // still lets us apply flag changes (notably \\Seen) to messages already stored
    // locally. This keeps read state synchronized while leaving the folder checkpoint
    // unchanged if the response also contains a new message whose headers we need.
    if (err == ErrorCode::ErrorParse) {
        logger->warn("syncFolderChangesViaCondstore - full fetch failed to parse for {}; retrying flags only", folder.path());
        ErrorCode fallbackErr = ErrorCode::ErrorNone;
        auto flagsKind = MailUtils::messagesRequestKindFor(session.storedCapabilities(), false);
        gmailFlagsFallback = session.storedCapabilities()->containsIndex(IMAPCapabilityGmail);
        if (gmailFlagsFallback) {
            // Gmail messages may be stored locally under All Mail while this worker
            // IDLEs on Inbox, so folder + UID is not a stable cross-folder key.
            flagsKind = IMAPMessagesRequestKind(flagsKind | IMAPMessagesRequestKindGmailMessageID);
        }
        result = session.syncMessagesByUID(&path, flagsKind, uids, modseq, &cb, &fallbackErr);
        if (fallbackErr != ErrorCode::ErrorNone) {
            throw SyncException(err, "syncFolderChangesViaCondstore - syncMessagesByUID");
        }
        flagsOnlyFallback = true;
    } else if (err != ErrorCode::ErrorNone) {
        throw SyncException(err, "syncFolderChangesViaCondstore - syncMessagesByUID");
    }

    // for modified messages, fetch local copy and apply changes
    Array * modifiedOrAdded = result->modifiedOrAddedMessages();
    IndexSet * vanished = result->vanishedMessages();
    
    logger->info("syncFolderChangesViaCondstore - Changes since HMODSEQ {}: {} changed, {} vanished",
                 modseq, modifiedOrAdded->count(), (vanished != nullptr) ? vanished->count() : 0);

    unsigned int unresolvedMessages = 0;
    for (unsigned int ii = 0; ii < modifiedOrAdded->count(); ii ++) {
        IMAPMessage * msg = (IMAPMessage *)modifiedOrAdded->objectAtIndex(ii);
        Query query;
        if (gmailFlagsFallback) {
            query = Query().equal("accountId", folder.accountId()).equal("gMsgId", to_string(msg->gmailMessageID()));
        } else if (flagsOnlyFallback) {
            query = Query().equal("remoteFolderId", folder.id()).equal("remoteUID", msg->uid());
        } else if (msg->gmailMessageID()) {
            string id = MailUtils::idForMessage(folder.accountId(), folder.path(), msg);
            query = Query().equal("id", id);
        } else {
            query = Query().equal("accountId", folder.accountId()).equal("remoteFolderId", folder.id())
                .equal("remoteUID", msg->uid());
        }
        auto local = store->find<Message>(query);
        
        if (local == nullptr) {
            if (flagsOnlyFallback) {
                // Headers were intentionally omitted, so this message cannot be
                // constructed yet. Preserve the old checkpoint and retry later.
                unresolvedMessages += 1;
                continue;
            }
            // Found message with an ID we've never seen in any folder. Add it!
            processor->insertFallbackToUpdateMessage(msg, folder, syncDataTimestamp);
        } else {
            // Found message with an existing ID. Update it's attributes & folderId.
            // Note: Could potentially have moved from another folder!
            processor->updateMessage(local.get(), msg, folder, syncDataTimestamp);
        }
    }
    
    // for deleted messages, collect UIDs and destroy. Note: vanishedMessages is only
    // populated when QRESYNC is available. IMPORTANT: vanished may include an infinite
    // range, like 12:* so we can't convert it to a fixed array.
    if (vanished != NULL) {
        vector<Query> queries = MailUtils::queriesForUIDRangesInIndexSet(folder.id(), vanished);
        for (Query & query : queries) {
            processor->unlinkMessagesMatchingQuery(query, unlinkPhase);
        }
    }

    if (unresolvedMessages == 0) {
        folder.localStatus()[LS_UIDNEXT] = remoteUIDNext;
        folder.localStatus()[LS_HIGHESTMODSEQ] = remoteModseq;
    } else {
        logger->warn("syncFolderChangesViaCondstore - recovered flags for existing messages but deferred {} new messages with unparseable headers", unresolvedMessages);
    }
}

void SyncWorker::cleanMessageCache(Folder & folder) {
    logger->info("Cleaning local cache and updating stats");
    
    // delete bodies we no longer want. Note: you can't do INNER JOINs within a DELETE
    // note: we only delete messages fetchedd more than 14 days ago to avoid deleting
    // old messages you're actively viewing / could still want
    SQLite::Statement purge(store->db(), "DELETE FROM MessageBody WHERE MessageBody.fetchedAt < datetime('now', '-14 days') AND MessageBody.id IN (SELECT Message.id FROM Message WHERE Message.remoteFolderId = ? AND Message.draft = 0 AND Message.date < ?)");
    purge.bind(1, folder.id());
    purge.bind(2, (double)(time(0) - maxAgeForBodySync(folder)));
    int purged = purge.exec();
    logger->info("-- {} message bodies deleted from local cache.", purged);
    // TODO BG: Remove them from the search index and remove attachments

    // update messages body stats
    folder.localStatus()[LS_BODIES_PRESENT] = countBodiesDownloaded(folder);
    folder.localStatus()[LS_BODIES_WANTED] = countBodiesNeeded(folder);
}

// Message Body Sync

time_t SyncWorker::maxAgeForBodySync(Folder & folder) {
    return 24 * 60 * 60 * 30 * 3; // three months TODO pref!
}

bool SyncWorker::shouldCacheBodiesInFolder(Folder & folder) {
    // who needs this stuff? probably nobody.
    if ((folder.role() == "spam") || (folder.role() == "trash")) {
        return false;
    }
    return true;
}

long long SyncWorker::countBodiesDownloaded(Folder & folder) {
    SQLite::Statement count(store->db(), "SELECT COUNT(Message.id) FROM Message INNER JOIN MessageBody ON MessageBody.id = Message.id WHERE MessageBody.value IS NOT NULL AND Message.remoteFolderId = ?");
    count.bind(1, folder.id());
    count.executeStep();
    return count.getColumn(0).getInt64();
}

long long SyncWorker::countBodiesNeeded(Folder & folder) {
    if (!shouldCacheBodiesInFolder(folder)) {
        return 0;
    }
    SQLite::Statement count(store->db(), "SELECT COUNT(Message.id) FROM Message WHERE Message.remoteFolderId = ? AND (Message.date > ? OR Message.draft = 1) AND Message.remoteUID > 0");
    count.bind(1, folder.id());
    count.bind(2, (double)(time(0) - maxAgeForBodySync(folder)));
    count.executeStep();
    return count.getColumn(0).getInt64();
}

/*
 Syncs the top N missing message bodies. Returns true if it did work, false if it did nothing.
 */
bool SyncWorker::syncMessageBodies(Folder & folder, IMAPFolderStatus & remoteStatus) {
    if (!shouldCacheBodiesInFolder(folder)) {
        return false;
    }

    vector<string> ids{};
    vector<shared_ptr<Message>> results{};

    // very slow query = 400ms+
    SQLite::Statement missing(store->db(), "SELECT Message.id, Message.remoteUID FROM Message LEFT JOIN MessageBody ON MessageBody.id = Message.id WHERE Message.accountId = ? AND Message.remoteFolderId = ? AND (Message.date > ? OR Message.draft = 1) AND Message.remoteUID > 0 AND MessageBody.id IS NULL ORDER BY Message.date DESC LIMIT 30");
    missing.bind(1, folder.accountId());
    missing.bind(2, folder.id());
    missing.bind(3, (double)(time(0) - maxAgeForBodySync(folder))); // three months TODO pref!
    while (missing.executeStep()) {
        if (missing.getColumn(1).getUInt() >= UINT32_MAX - 2) {
            continue; // message is scheduled for cleanup
        }
        ids.push_back(missing.getColumn(0).getString());
    }
    
    SQLite::Statement stillMissing(store->db(), "SELECT Message.* FROM Message LEFT JOIN MessageBody ON MessageBody.id = Message.id WHERE Message.id IN (" + MailUtils::qmarks(ids.size()) + ") AND MessageBody.id IS NULL");
    SQLite::Statement insertPlaceholder(store->db(), "INSERT OR IGNORE INTO MessageBody (id, value) VALUES (?, ?)");

    {
        MailStoreTransaction transaction { store, "syncMessageBodies" };

        // very fast query for the messages found during very slow query that still have no message body.
        // Inserting empty message body reserves them for processing here. We do this within a transaction
        // to ensure we don't process the same message twice.
        int ii = 1;
        for (auto id : ids) {
            stillMissing.bind(ii++, id);
        }
        while (stillMissing.executeStep()) {
            results.push_back(make_shared<Message>(stillMissing));
        }
        if (results.size() < ids.size()) {
            logger->info("Body for {} messages already being fetched.", ids.size() - results.size());
        }

        for (auto result : results) {
            // write a blank entry into the MessageBody table so we'll only try to fetch each
            // message once. Otherwise a persistent ErrorFetch or crash for a single message
            // can cause the account to stay "syncing" forever.
            insertPlaceholder.bind(1, result->id());
            insertPlaceholder.bind(2);
            insertPlaceholder.exec();
            insertPlaceholder.reset();
        }

        transaction.commit();
    }

    json & ls = folder.localStatus();
    if (!ls.count(LS_BODIES_PRESENT) || !ls[LS_BODIES_PRESENT].is_number()) {
        ls[LS_BODIES_PRESENT] = 0;
    }
    
    for (auto result : results) {
        // increment local sync state - it's fine if this sometimes fails to save,
        // we recompute the value via COUNT(*) during cleanup
        ls[LS_BODIES_PRESENT] = ls[LS_BODIES_PRESENT].get<long long>() + 1;

        // attempt to fetch the message boy
        syncMessageBody(result.get());
    }
    
    return results.size() > 0;
}

void SyncWorker::syncMessageBody(Message * message) {
    if (account->usesSmarterMailAPI()) {
        syncSmarterMailMessageBody(message);
        return;
    }
    // allocated mailcore objects freed when `pool` is removed from the stack
    AutoreleasePool pool;
    
    IMAPProgress cb;
    ErrorCode err = ErrorCode::ErrorNone;
    string folderPath = message->remoteFolder()["path"].get<string>();
    String path(AS_MCSTR(folderPath));
    
    Data * data = session.fetchMessageByUID(&path, message->remoteUID(), &cb, &err);
    if (err != ErrorNone) {
        logger->error("Unable to fetch body for message \"{}\" ({} UID {}). Error {}",
                      message->subject(), folderPath, message->remoteUID(), ErrorCodeToTypeMap[err]);

        if (err == ErrorFetch) {
            // Syncing message bodies can fail often, because we query our local store
            // and the sync worker may not have updated it yet. Messages, esp. drafts,
            // can just disappear.

            // oh well.
            return;
        }

        throw SyncException(err, "syncMessageBody - fetchMessageByUID");
    }
    if (data == nullptr) {
        logger->error("fetchMessageByUID returned null data for message \"{}\" ({} UID {})",
                      message->subject(), folderPath, message->remoteUID());
        return;
    }
    MessageParser * messageParser = MessageParser::messageParserWithData(data);
    if (messageParser == nullptr) {
        logger->error("MessageParser::messageParserWithData returned null for message \"{}\" ({} UID {})",
                      message->subject(), folderPath, message->remoteUID());
        return;
    }
    processor->retrievedMessageBody(message, messageParser);
}

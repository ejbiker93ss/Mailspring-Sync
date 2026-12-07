//
//  MailProcessor.cpp
//  MailSync
//
//  Created by Ben Gotow on 6/20/17.
//  Copyright © 2017 Foundry 376. All rights reserved.
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the SummerMail-Sync package.
//

#include "MailProcessor.hpp"
#include "SmarterMailRawMessage.hpp"
#include "MailStoreTransaction.hpp"
#include "MailUtils.hpp"
#include "File.hpp"
#include "constants.h"
#include "SmarterMailHeaders.hpp"

#include <algorithm>
#include <cctype>
#include <set>

#if defined(_MSC_VER)
#include <direct.h>
#include <codecvt>
#include <locale>
#endif

using namespace std;
using nlohmann::json;

class CleanHTMLBodyRendererTemplateCallback : public Object, public HTMLRendererTemplateCallback {
    mailcore::String * templateForMainHeader(MessageHeader * header) {
        return MCSTR("");
    }

    mailcore::String * templateForAttachment(AbstractPart * part) {
        return MCSTR("");
    }

    mailcore::String * templateForAttachmentSeparator() {
        return MCSTR("");
    }
    
    // Normally this calls through to XMLTidy but we have our own sanitizer at the Javascript
    // level and Tidy has led to some bugs due to its very strict parsing:
    // https://github.com/Foundry376/Mailspring/issues/301#issuecomment-342265351
    mailcore::String * cleanHTMLForPart(mailcore::String * html) {
        return html;
    }

    // TODO: Image attachments can be added to the middle of messages
    // by putting them between two HTML parts and we can render them
    // within the body this way. However the attachments don't have cid's,
    // and the client expects to filter attachments based on whether they
    // have cids.
    
//    mailcore::String * templateForImage(AbstractPart * part) {
//        MailUtils::idForFilePart(part)
//        return MCSTR("<img src=\"{{CONTENTID}}\" data-size=\"{{SIZE}}\" data-filename=\"{{FILENAME}}\" />");
//    }
//
//    bool canPreviewPart(AbstractPart * part) {
//        string t = part->mimeType()->UTF8Characters();
//        
//        if ((t == "image/png") || (t == "image/jpeg") || (t == "image/jpg") || (t == "image/gif")) {
//            return true;
//        }
//        return false;
//    }
};

string stringByAppendingOrSkipping(string input, string val) {
    auto valWithSpace = " " + val;
    if (input.find(valWithSpace) != std::string::npos) {
        return input;
    }
    return input + valWithSpace;
}

MailProcessor::MailProcessor(shared_ptr<Account> account, MailStore * store) :
    store(store),
    account(account),
    logger(spdlog::get("logger"))
{

}

shared_ptr<Message> MailProcessor::insertFallbackToUpdateMessage(IMAPMessage * mMsg, Folder & folder, time_t syncDataTimestamp) {
    // A physical copy has its own UID and folder even when Message-ID, date and
    // recipients match a copy in Sent/Inbox. Prefer that identity on refresh.
    auto physical = store->find<Message>(Query().equal("accountId", folder.accountId())
        .equal("remoteFolderId", folder.id()).equal("remoteUID", (double)mMsg->uid()));
    if (physical) {
        updateMessage(physical.get(), mMsg, folder, syncDataTimestamp);
        return physical;
    }
    try {
        return insertMessage(mMsg, folder, syncDataTimestamp);
    } catch (const SQLite::Exception & ex) {
        if (ex.getErrorCode() != 19) { // constraint failed
            throw;
        }
        Query q = Query().equal("accountId", folder.accountId()).equal("remoteFolderId", folder.id())
            .equal("remoteUID", (double)mMsg->uid());
        if (mMsg->gmailMessageID()) q = Query().equal("id", MailUtils::idForMessage(folder.accountId(), folder.path(), mMsg));
        auto localMessage = store->find<Message>(q);
        if (localMessage.get() == nullptr) {
            throw;
        }
        updateMessage(localMessage.get(), mMsg, folder, syncDataTimestamp);
        return localMessage;
    }
}

shared_ptr<Message> MailProcessor::insertMessage(IMAPMessage * mMsg, Folder & folder, time_t syncDataTimestamp) {
    shared_ptr<Message> msg = make_shared<Message>(mMsg, folder, syncDataTimestamp);
    if (!mMsg->gmailMessageID()) {
        auto existing = store->find<Message>(Query().equal("id", msg->id()));
        if (existing && (existing->remoteFolderId() != folder.id() || existing->remoteUID() != mMsg->uid())) {
            const string base = msg->id();
            msg->_data["physicalBaseId"] = base;
            msg->_data["id"] = base + ":" + folder.id() + ":" + to_string(mMsg->uid());
        }
    }
    shared_ptr<Thread> thread = nullptr;

    Array * references = mMsg->header()->references();
    if (references == nullptr) {
        references = new Array();
        references->autorelease();
    }

    {
        MailStoreTransaction transaction{store, "insertMessage"};

        // Find the correct thread

        if (mMsg->gmailThreadID()) {
            Query query = Query().equal("gThrId", to_string(mMsg->gmailThreadID()));
            thread = store->find<Thread>(query);
            
        } else if (!mMsg->header()->isMessageIDAutoGenerated()) {
            // find an existing thread using the references. Note - a rouge client could
            // throw a lot of shit in here, limit the number of refs we look at to 50.
            // TODO: It appears we should technically use the first 1 and then last 49.
            int refcount = min(50, (int)references->count());
            SQLite::Statement tQuery(store->db(), "SELECT Thread.* FROM Thread INNER JOIN ThreadReference ON ThreadReference.threadId = Thread.id WHERE ThreadReference.accountId = ? AND ThreadReference.headerMessageId IN (" + MailUtils::qmarks(1 + refcount) + ") LIMIT 1");
            tQuery.bind(1, msg->accountId());
            tQuery.bind(2, msg->headerMessageId());
            for (int i = 0; i < refcount; i ++) {
                String * ref = (String *)references->objectAtIndex(i);
                // Skip null entries that could arise from malformed reference headers
                if (ref == nullptr) {
                    tQuery.bind(3 + i, "");
                    continue;
                }
                tQuery.bind(3 + i, ref->UTF8Characters());
            }
            if (tQuery.executeStep()) {
                thread = make_shared<Thread>(tQuery);
            }
        }
        
        if (thread == nullptr) {
            // TODO: could move to message save hooks
            thread = make_shared<Thread>(msg->id(), account->id(), msg->subject(), mMsg->gmailThreadID());
        }
        
        msg->setThreadId(thread->id());

        // Apply the new message's attributes to the thread (folder/label refcounts,
        // unread/starred counters, timestamps) BEFORE saving the thread. This avoids
        // Message::afterSave re-loading and re-saving the thread a second time.
        auto allLabels = store->allLabelsCache(msg->accountId());
        MessageSnapshot empty = MessageEmptySnapshot;
        thread->applyMessageAttributeChanges(empty, msg.get(), allLabels);
        msg->captureSnapshot();
        msg->_skipThreadUpdatesAfterSave = true;

        // Index the thread metadata for search. We only do this once and it'd
        // be costly to make it part of the save hooks.
        appendToThreadSearchContent(thread.get(), msg.get(), nullptr);
        store->save(thread.get());
        store->save(msg.get());
        
        // Make the thread accessible by all of the message references
        upsertThreadReferences(thread->id(), thread->accountId(), msg->headerMessageId(), references);

        transaction.commit();
    }

    upsertContacts(msg.get());

    return msg;
}

void MailProcessor::updateMessage(Message * local, IMAPMessage * remote, Folder & folder, time_t syncDataTimestamp)
{
    if (local->syncedAt() > syncDataTimestamp) {
        logger->warn("Ignoring changes to {}, local data is newer {} < {}", local->subject(), syncDataTimestamp, local->syncedAt());
        return;
    }
    
    auto updated = MessageAttributesForMessage(remote);
    auto jlabels = json(updated.labels);

    // Priority folder check: prevent lower-priority folders from claiming messages
    // that already belong to higher-priority folders. This fixes "flickering" on
    // iCloud where the same message genuinely exists in multiple folders simultaneously.
    //
    // On standard IMAP servers (FastMail, etc.), messages MOVE between folders
    // (DELETE from source + APPEND to destination). The "latest folder wins" behavior
    // is correct for these servers. The priority check is only needed for iCloud's
    // non-standard behavior where the same message appears in multiple folders at once.
    string currentFolderId = local->remoteFolderId();
    bool isICloud = account->isICloud();

    if (isICloud && folder.id() != currentFolderId && !currentFolderId.empty()) {
        bool isUnlinked = local->remoteUID() > UINT32_MAX - 5;

        if (isUnlinked) {
            // Message was unlinked (deleted from current folder) - allow reclaim
            logger->info("- Message {} was unlinked, allowing reclaim by folder {}",
                        local->id(), folder.path());
        } else {
            // Compare folder priorities to determine if update is allowed
            json currentRemoteFolder = local->remoteFolder();
            string currentRole = "";
            if (currentRemoteFolder.contains("role") && currentRemoteFolder["role"].is_string()) {
                currentRole = currentRemoteFolder["role"].get<string>();
            }

            int newPriority = MailUtils::priorityForFolderRole(folder.role());
            int currentPriority = MailUtils::priorityForFolderRole(currentRole);

            if (newPriority < currentPriority) {
                // New folder has higher priority (lower number) - allow upgrade
                logger->info("- Message {} upgrading from {} ({}) to {} ({})",
                            local->id(), currentFolderId, currentRole, folder.id(), folder.role());
            } else {
                // Current folder has equal or higher priority - block folder change
                logger->info("- Message {} staying in {} (priority {}), ignoring folder {} (priority {})",
                            local->id(), currentFolderId, currentPriority, folder.id(), newPriority);
                return;
            }
        }
    }

    bool noChanges = remote->size() == 0 || local->_data.value("size", (uint64_t)0) == remote->size();
    if (updated.unread != local->isUnread()) {
        if (noChanges) logger->info("- Updating message {}", local->id());
        logger->info("-- Unread ({} to {})", local->isUnread(), updated.unread);
        noChanges = false;
    }
    if (updated.starred != local->isStarred()) {
        if (noChanges) logger->info("- Updating message {}", local->id());
        logger->info("-- Starred ({} to {})", local->isStarred(), updated.starred);
        noChanges = false;
    }
    if (updated.draft != local->isDraft()) {
        if (noChanges) logger->info("- Updating message {}", local->id());
        logger->info("-- Starred ({} to {})", local->isDraft(), updated.draft);
        noChanges = false;
    }
    if (updated.uid != local->remoteUID()) {
        if (noChanges) logger->info("- Updating message {}", local->id());
        logger->info("-- UID ({} to {})", local->remoteUID(), updated.uid);
        noChanges = false;
    }
    if (folder.id() != local->remoteFolderId()) {
        if (noChanges) logger->info("- Updating message {}", local->id());
        logger->info("-- FolderID ({} to {})", local->remoteFolderId(), folder.id());
        noChanges = false;
    }
    if (jlabels != local->remoteXGMLabels()) {
        if (noChanges) logger->info("- Updating message {}", local->id());
        logger->info("-- XGMLabels ({} to {})", local->remoteXGMLabels().dump(), jlabels.dump());
        noChanges = false;
    }

    if (noChanges) {
        return;
    }

    {
        MailStoreTransaction transaction{store, "updateMessage"};
    
        local->setUnread(updated.unread);
        if (remote->size() > 0) local->_data["size"] = remote->size();
        local->setStarred(updated.starred);
        local->setDraft(updated.draft);
        local->setRemoteUID(updated.uid);
        local->setRemoteFolder(&folder);
        local->setSyncedAt(syncDataTimestamp);
        local->setClientFolder(&folder);
        local->setRemoteXGMLabels(jlabels);
        
        // Save the message - this will automatically find and update the counters
        // on the thread we just created. Kind of a shame to find it twice but oh well.
        store->save(local);

        transaction.commit();
    }
}

namespace {

// Lowercase + trim ASCII whitespace. Uses unsigned-char lambdas because
// the C ctype functions are UB on negative `char` values, and these headers
// can carry arbitrary bytes from the public Internet.
std::string lowerTrimmed(const std::string & s) {
    auto isWs = [](unsigned char c) { return std::isspace(c) != 0; };
    auto first = std::find_if_not(s.begin(), s.end(), isWs);
    auto last  = std::find_if_not(s.rbegin(), s.rend(), isWs).base();
    if (first >= last) return {};
    std::string out(first, last);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// Classify an Importance / X-MSMail-Priority value to one of
// "high" / "low" / "normal", or empty if unrecognized. Token-based to avoid
// substring false positives like "abnormal" matching "normal" or
// "highly recommended" matching "high".
std::string classifyImportanceText(const std::string & raw) {
    std::string v = lowerTrimmed(raw);
    if (v.empty()) return {};
    // Outlook/MAPI extended values that some gateways pass through verbatim.
    if (v.compare(0, 12, "above normal") == 0) return "high";
    if (v.compare(0, 12, "below normal") == 0) return "low";
    // Otherwise compare the first whitespace/comment-delimited token.
    auto cut = v.find_first_of(" \t(,;");
    std::string token = (cut == std::string::npos) ? v : v.substr(0, cut);
    if (token == "high")   return "high";
    if (token == "low")    return "low";
    if (token == "normal") return "normal";
    return {};
}

// X-Priority: numeric scale 1-5 per RFC 2076. Other digits and non-digit
// values are treated as unrecognized so the caller can fall through.
std::string classifyXPriority(const std::string & raw) {
    std::string v = lowerTrimmed(raw);
    if (v.empty() || !std::isdigit(static_cast<unsigned char>(v[0]))) return {};
    switch (v[0]) {
        case '1': case '2': return "high";
        case '3':           return "normal";
        case '4': case '5': return "low";
        default:            return {};
    }
}

} // namespace

void MailProcessor::repairSmarterMailThread(Message * message, MessageHeader * header, const string & parentMessageId) {
    if (!account->usesSmarterMailAPI() || !header) return;
    // Some API/raw responses HTML-encode IDs. Normalize before matching old
    // cache rows, and never allow a sparse detail response to erase known refs.
    auto normalize = [](String * value) -> string {
        if (!value) return "";
        const string ids = SmarterMailHeaders::ids(value->UTF8Characters());
        return ids.empty() ? "" : ids.substr(1, ids.find('>') - 1);
    };
    const string mid = header->isMessageIDAutoGenerated() ? "" : normalize(header->messageID());
    if (mid.empty() && parentMessageId.empty()) return;
    Array * refs = header->references();
    if (!refs) refs = Array::array();
    Array * normalizedRefs = Array::array();
    for (unsigned int i = 0; i < refs->count(); ++i) {
        const string id = normalize((String *)refs->objectAtIndex(i));
        if (!id.empty()) normalizedRefs->addObject(AS_MCSTR(id));
    }
    refs = normalizedRefs;
    MailStoreTransaction transaction{store, "repairSmarterMailThread"};
    // Refresh in the transaction: the foreground body worker may have healed it.
    auto current = store->find<Message>(Query().equal("id", message->id()));
    if (!current) return;
    set<string> threadIds{current->threadId()};
    if (!parentMessageId.empty()) {
        auto parent = store->find<Message>(Query().equal("accountId", account->id()).equal("id", parentMessageId));
        if (parent && parent->id() != current->id()) {
            threadIds.insert(parent->threadId());
            current->_data["smReplyParentId"] = parent->id();
        }
    }
    // Heal references to older HTML-escaped rows without a mailbox scan.
    vector<string> identities{mid};
    for (unsigned int i = 0; i < refs->count() && i < 50; ++i) identities.push_back(((String *)refs->objectAtIndex(i))->UTF8Characters());
    for (const auto & id : identities) {
        if (id.empty()) continue;
        for (const auto & variant : {id, "<" + id + ">", "&lt;" + id + "&gt;"}) {
            auto matches = store->findAll<Message>(Query().equal("accountId", account->id()).equal("headerMessageId", variant));
            for (const auto & match : matches) threadIds.insert(match->threadId());
        }
    }
    const int count = min(50, (int)refs->count());
    SQLite::Statement matches(store->db(), "SELECT DISTINCT threadId FROM ThreadReference WHERE accountId = ? AND headerMessageId IN (" + MailUtils::qmarks(count + 1) + ")");
    matches.bind(1, account->id());
    matches.bind(2, mid);
    for (int i = 0; i < count; ++i) {
        auto ref = (String *)refs->objectAtIndex(i);
        matches.bind(i + 3, ref ? ref->UTF8Characters() : "");
    }
    while (matches.executeStep()) threadIds.insert(matches.getColumn(0).getString());
    auto target = store->find<Thread>(Query().equal("id", current->threadId()));
    if (!target) return;
    const auto labels = store->allLabelsCache(account->id());
    for (const auto & sourceId : threadIds) {
        if (sourceId == target->id()) continue;
        auto source = store->find<Thread>(Query().equal("id", sourceId).equal("accountId", account->id()));
        if (!source) continue;
        auto messages = store->findAll<Message>(Query().equal("threadId", sourceId).equal("accountId", account->id()));
        for (auto & moved : messages) {
            source->applyMessageAttributeChanges(moved->getSnapshot(), nullptr, labels);
            target->applyMessageAttributeChanges(MessageEmptySnapshot, moved.get(), labels);
            moved->setThreadId(target->id());
            moved->_skipThreadUpdatesAfterSave = true;
            store->save(moved.get());
            appendToThreadSearchContent(target.get(), moved.get(), nullptr);
        }
        SQLite::Statement copyRefs(store->db(), "INSERT OR IGNORE INTO ThreadReference (threadId, accountId, headerMessageId) SELECT ?, accountId, headerMessageId FROM ThreadReference WHERE threadId = ? AND accountId = ?");
        copyRefs.bind(1, target->id()); copyRefs.bind(2, sourceId); copyRefs.bind(3, account->id()); copyRefs.exec();
        SQLite::Statement deleteRefs(store->db(), "DELETE FROM ThreadReference WHERE threadId = ? AND accountId = ?");
        deleteRefs.bind(1, sourceId); deleteRefs.bind(2, account->id()); deleteRefs.exec();
        if (source->searchRowId()) {
            SQLite::Statement searchBody(store->db(), "SELECT body FROM ThreadSearch WHERE rowid = ?");
            searchBody.bind(1, (double)source->searchRowId());
            if (searchBody.executeStep()) {
                const string body = searchBody.getColumn(0).getString();
                appendToThreadSearchContent(target.get(), nullptr, AS_MCSTR(body));
            }
        }
        store->remove(source.get());
    }
    store->save(target.get());
    if (!mid.empty()) {
        upsertThreadReferences(target->id(), account->id(), mid, refs);
        current->_data["hMsgId"] = mid;
    }
    if (refs->count() || !current->_data.count("references")) current->_data["references"] = json::array();
    for (unsigned int i = 0; i < refs->count(); ++i) {
        auto ref = (String *)refs->objectAtIndex(i);
        if (ref && ref->length() > 0) current->_data["references"].push_back(ref->UTF8Characters());
    }
    auto reply = header->inReplyTo();
    if (reply && reply->count()) current->_data["rthMsgId"] = normalize((String *)reply->lastObject());
    store->save(current.get());
    message->_data["hMsgId"] = current->_data["hMsgId"];
    if (current->_data.count("smReplyParentId")) message->_data["smReplyParentId"] = current->_data["smReplyParentId"];
    message->_data["references"] = current->_data["references"];
    message->setThreadId(target->id());
    if (current->_data.count("rthMsgId")) message->_data["rthMsgId"] = current->_data["rthMsgId"];
    transaction.commit();
}

bool MailProcessor::retrievedMessageBody(Message * message, MessageParser * parser,
                                         const function<string(const string &)> & htmlTransform) {
    CleanHTMLBodyRendererTemplateCallback * htmlCallback = new CleanHTMLBodyRendererTemplateCallback();
    const char * bodyRepresentation;
    bool bodyIsPlaintext;
    string transformedBody;
    
    Array * partAttachments = Array::array();
    Array * htmlInlineAttachments = Array::array();

    // Note - exposed this lower level API manually so that we can avoid running this renderer three
    // times to retrieve attachments, relatedAttachments, message HTML separately. The code seems to build
    // and discard things you don't ask for.
    String * html = parser->htmlRenderingAndAttachments(htmlCallback, partAttachments, htmlInlineAttachments);
    if (html == NULL) {
        logger->warn("Failed to render message body for message {}: parser returned null", message->id());
        MC_SAFE_RELEASE(htmlCallback);
        return false;
    }
    String * text = html;

    if (html->hasPrefix(MCSTR("PLAINTEXT:"))) {
        text = html->substringFromIndex(10);
        bodyIsPlaintext = true;
    } else {
        bodyIsPlaintext = false;
    }
    // Original MIME recovery can bypass the structured HTML decoder. Repair
    // complete escaped documents here too, before deriving the preview.
    if (account->usesSmarterMailAPI() &&
        (SmarterMailRawMessage::isEscapedHTMLDocument(text->UTF8Characters()) ||
         (bodyIsPlaintext && SmarterMailRawMessage::isBareHTMLDocument(text->UTF8Characters())))) {
        html = AS_MCSTR(SmarterMailRawMessage::decodeEscapedHTMLDocument(text->UTF8Characters()));
        bodyIsPlaintext = false;
    }
    if (bodyIsPlaintext) {
        transformedBody = text->UTF8Characters();
    } else {
        String * flattenedHTML = html->flattenHTML();
        if (flattenedHTML != NULL) {
            text = flattenedHTML->stripWhitespace();
        } else {
            // flattenHTML failed, use empty string to avoid crash
            text = MCSTR("");
        }
        transformedBody = html->UTF8Characters();
    }
    if (!bodyIsPlaintext && htmlTransform) transformedBody = htmlTransform(transformedBody);
    bodyRepresentation = transformedBody.c_str();
    MC_SAFE_RELEASE(htmlCallback);

    // A few SmarterMail builds return a final MIME delimiter as their
    // structured body. MailCore accepts that fragment as plaintext, so reject
    // it here before it can poison the local cache. The caller can then use
    // the full raw MIME representation for this exceptional message only.
    if (account->usesSmarterMailAPI() && SmarterMailRawMessage::isClosingBoundaryOnly(transformedBody)) {
        logger->warn("Rejected closing MIME boundary returned as message body for {}", message->id());
        return false;
    }

    // build file containers for the attachments and write them to disk
    Array attachments = Array();
    attachments.addObjectsFromArray(partAttachments);
    attachments.addObjectsFromArray(htmlInlineAttachments);
    
    vector<File> files;
    for (int ii = 0; ii < attachments.count(); ii ++) {
        Attachment * a = (Attachment *)attachments.objectAtIndex(ii);
        if (a->contentID() && a->isInlineAttachment() == false) {
            // This is suspicious - the item has a content ID but we don't think it's an attachment?
            // Look in the content of the message for "cid:XXX". If we find it, the MIME was missing
            // the Content-Disposition but the client should render it inline.
            if (html->locationOfString(MCSTR("cid:")->stringByAppendingString(a->contentID())) != -1) {
                a->setInlineAttachment(true);
            }
        }
        
        File f = File(message, a);
        
        bool duplicate = false;
        for (auto & other : files) {
            if (other.partId() == string(a->partID()->UTF8Characters())) {
                duplicate = true;
                logger->info("Attachment is duplicate: {}", f.toJSON().dump());
                break;
            }
        }
        
        // Sometimes the HTML will reference "cid:filename.png@123123garbage" and the file will
        // not have a contentId. The client does not support this, so if cid:filename.png appears
        // in the body we manually make it the contentId
        if (f.contentId().is_null() && strstr(bodyRepresentation, ("cid:" + f.filename()).c_str()) != nullptr) {
            f.setContentId(f.filename());
        }

        if (!duplicate) {
            if (!retrievedFileData(&f, a->data())) {
                logger->info("Could not save file data!");
            }
            files.push_back(f);
        }
    }
    
    // enter transaction
    {
        MailStoreTransaction transaction{store, "retrievedMessageBody"};

        // The message was loaded before its body was requested. If it was removed
        // meanwhile, there is nothing left to attach the body to.
        if (account->usesSmarterMailAPI() && !message->refreshMutableState(store)) return true;

        // write body to the MessageBodies table
        SQLite::Statement insert(store->db(), "REPLACE INTO MessageBody (id, value, fetchedAt) VALUES (?, ?, datetime('now'))");
        insert.bind(1, message->id());
        insert.bind(2, bodyRepresentation);
        insert.exec();
        
        // write files to the files table
        
        // try to save the files to the database. We don't care about failures here -
        // it's possible the files are already there if we're re-fetching this message
        // for some reason and we haven't loaded the existing ones.
        for (auto & file : files) {
            try {
                store->save(&file);
            } catch (SQLite::Exception &) {
                logger->warn("Unable to insert file ID {} - it must already exist.", file.id());
            }
        }
        
        // append the body text to the thread's FTS5 search index
        auto thread = store->find<Thread>(Query().equal("id", message->threadId()));
        if (thread.get() != nullptr) {
            appendToThreadSearchContent(thread.get(), nullptr, text);
        }

        // write the message snippet. This also gives us the database trigger!
        message->setSnippet(text->substringToIndex(400)->UTF8Characters());
        message->setPlaintext(bodyIsPlaintext);
        message->setBodyForDispatch(bodyRepresentation);
        message->setFiles(files);

        // extract additional headers from the full message that weren't available
        // during initial sync (which only fetches IMAP ENVELOPE)
        MessageHeader * msgHeader = parser->header();
        if (msgHeader != nullptr) {
            String * listUnsub = msgHeader->extraHeaderValueForName(MCSTR("List-Unsubscribe"));
            String * listUnsubPost = msgHeader->extraHeaderValueForName(MCSTR("List-Unsubscribe-Post"));

            if (listUnsub != nullptr) {
                message->_data["hListUnsub"] = listUnsub->UTF8Characters();
            }
            if (listUnsubPost != nullptr) {
                message->_data["hListUnsubPost"] = listUnsubPost->UTF8Characters();
            }

            // Resolve message importance to a canonical "high" / "low" / "normal".
            // Precedence: Importance > X-Priority > X-MSMail-Priority. The Importance
            // header is authoritative when present — if its value is unrecognized we
            // stop the chain rather than fall through to lower-precedence headers
            // that might contradict an explicitly-set Importance.
            string importance;
            if (String * h = msgHeader->extraHeaderValueForName(MCSTR("Importance"))) {
                importance = classifyImportanceText(h->UTF8Characters());
            } else {
                if (String * h = msgHeader->extraHeaderValueForName(MCSTR("X-Priority"))) {
                    importance = classifyXPriority(h->UTF8Characters());
                }
                if (importance.empty()) {
                    if (String * h = msgHeader->extraHeaderValueForName(MCSTR("X-MSMail-Priority"))) {
                        importance = classifyImportanceText(h->UTF8Characters());
                    }
                }
            }
            if (!importance.empty()) {
                message->_data["hImportance"] = importance;
            }
        }

        store->save(message);
        
        transaction.commit();
    }
    return true;
}


bool MailProcessor::retrievedFileData(File * file, Data * data) {
    string root = MailUtils::getEnvUTF8("CONFIG_DIR_PATH") + FS_PATH_SEP + "files";
    string path = MailUtils::pathForFile(root, file, true);
#ifdef _MSC_VER
    wstring_convert<codecvt_utf8<wchar_t>, wchar_t> convert;
    return (data->writeToFile(AS_WIDE_MCSTR(convert.from_bytes(path))) == ErrorNone);
#else
    return (data->writeToFile(AS_MCSTR(path)) == ErrorNone);
#endif
}

void MailProcessor::unlinkMessagesMatchingQuery(Query & query, int phase)
{
    // Note: This method may be called with a Query() returning the entire folder
    // in case of UIDInvalidity. Loading + saving is super inefficient in this rare case,
    // but the field is currently both in the JSON and in a separate column. In the future
    // we may want to make the column the sole source of truth, but it looks like a
    // complicated change because _data is used for cloning models, etc and inflation
    // is very abstracted.
    
    logger->info("Unlinking messages {} no longer present in remote range.", query.getSQL());
    
    {
        MailStoreTransaction transaction{store, "unlinkMessagesMatchingQuery"};

        auto deletedMsgs = store->findAll<Message>(query);
        bool logSubjects = deletedMsgs.size() < 20;

        logger->info("-- {} matches.", deletedMsgs.size());

        for (const auto msg : deletedMsgs) {
            if (msg->remoteUID() > UINT32_MAX - 5) {
                // we unlinked this message in a previous cycle and it will be deleted momentarily.
                continue;
            }

            // don't spam the logs when a zillion messages are being deleted
            if (logSubjects) {
                logger->info("-- Unlinking \"{}\" ({})", msg->subject(), msg->id());
            }
            // Only remoteUID is changing, which doesn't affect thread counters
            // (not in MessageSnapshot). Skip the expensive afterSave thread update.
            msg->_skipThreadUpdatesAfterSave = true;
            msg->setRemoteUID(UINT32_MAX - phase);
            store->save(msg.get());
        }

        // we know we don't need to emit this change because the client can't see the remoteUID,
        // the only change that we make here.
        store->unsafeEraseTransactionDeltas();
        transaction.commit();
    }
}

void MailProcessor::deleteMessagesStillUnlinkedFromPhase(int phase)
{
    bool more = true;
    int chunkSize = 100;
    int iterations = 0;
    
    // If the user deletes (and we unlink) a zillion messages, we:
    //
    // - Delete 100 per transaction to avoid creating a very long-running transaction
    //
    // - Bail after 10 iterations. There's really no harm in deleting messages slowly
    //   since we've unlinked them and they're not visible in the client. We might
    //   even discover we want them again after all in a large new folder we're pulling
    //   down in chunks.

    while (more && iterations < 10) {
        MailStoreTransaction transaction{store, "deleteMessagesStillUnlinked"};
        iterations ++;

        auto q = Query().equal("accountId", account->id()).equal("remoteUID", UINT32_MAX - phase).limit(chunkSize);
        auto messages = store->findAll<Message>(q);
        if (messages.size() < chunkSize){
            more = false;
        }
        
        if (messages.size()) {
            logger->info("-- Removing {} unlinked messages", messages.size());
        }
        for (auto const & msg : messages) {
            if (iterations == 1 && !more) { // only log subjects if <100 total
                logger->info("-- Removing \"{}\" ({})", msg->subject(), msg->id());
            }
            store->remove(msg.get());
        }
        
        // send the deltas
        transaction.commit();
    }
}

void MailProcessor::indexRecoveredMessageRecipients(Message * message) {
    auto thread = store->find<Thread>(Query().equal("id", message->threadId()));
    if (!thread) return;
    const auto previousSearchRowId = thread->searchRowId();
    appendToThreadSearchContent(thread.get(), message, nullptr);
    if (thread->searchRowId() != previousSearchRowId) store->save(thread.get());
}

void MailProcessor::appendToThreadSearchContent(Thread * thread, Message * messageToAppendOrNull, String * bodyToAppendOrNull) {
    string to = "";
    string from = "";
    string categories = thread->categoriesSearchString();
    string body = "";
    
    // retrieve the current index if there is one
    if (thread->searchRowId()) {
        SQLite::Statement existing(store->db(), "SELECT to_, from_, body FROM ThreadSearch WHERE rowid = ?");
        existing.bind(1, (double)thread->searchRowId());
        if (existing.executeStep()) {
            to = existing.getColumn("to_").getString();
            from = existing.getColumn("from_").getString();
            body = existing.getColumn("body").getString();
        }
    }
    
    if (messageToAppendOrNull != nullptr) {
        for (auto c : messageToAppendOrNull->to()) {
            if (c.count("email")) { to = stringByAppendingOrSkipping(to, c["email"].get<string>()); }
            if (c.count("name")) { to = stringByAppendingOrSkipping(to, c["name"].get<string>()); }
        }
        for (auto c : messageToAppendOrNull->cc()) {
            if (c.count("email")) { to = stringByAppendingOrSkipping(to, c["email"].get<string>()); }
            if (c.count("name")) { to = stringByAppendingOrSkipping(to, c["name"].get<string>()); }
        }
        for (auto c : messageToAppendOrNull->bcc()) {
            if (c.count("email")) { to = stringByAppendingOrSkipping(to, c["email"].get<string>()); }
            if (c.count("name")) { to = stringByAppendingOrSkipping(to, c["name"].get<string>()); }
        }
        for (auto c : messageToAppendOrNull->from()) {
            if (c.count("email")) { from = stringByAppendingOrSkipping(from, c["email"].get<string>()); }
            if (c.count("name")) { from = stringByAppendingOrSkipping(from, c["name"].get<string>()); }
        }
    }
    
    if (bodyToAppendOrNull != nullptr) {
        body = body + " " + bodyToAppendOrNull->substringToIndex(5000)->UTF8Characters();
    }
    
    if (thread->searchRowId()) {
        SQLite::Statement update(store->db(), "UPDATE ThreadSearch SET to_ = ?, from_ = ?, body = ?, categories = ? WHERE rowid = ?");
        update.bind(1, to);
        update.bind(2, from);
        update.bind(3, body);
        update.bind(4, categories);
        update.bind(5, (double)thread->searchRowId());
        update.exec();
    } else {
        SQLite::Statement insert(store->db(), "INSERT INTO ThreadSearch (subject, to_, from_, body, categories, content_id) VALUES (?, ?, ?, ?, ?, ?)");
        insert.bind(1, thread->subject());
        insert.bind(2, to);
        insert.bind(3, from);
        insert.bind(4, body);
        insert.bind(5, categories);
        insert.bind(6, thread->id());
        insert.exec();
        thread->setSearchRowId(store->db().getLastInsertRowid());
    }
}

void MailProcessor::upsertThreadReferences(string threadId, string accountId, string headerMessageId, Array * references) {
    SQLite::Statement query(store->db(), "INSERT OR IGNORE INTO ThreadReference (threadId, accountId, headerMessageId) VALUES (?,?,?)");
    query.bind(1, threadId);
    query.bind(2, accountId);
    query.bind(3, headerMessageId);
    query.exec();
    query.reset();

    // Index the first reference (thread root) and last N-1 references (most recent).
    // This ensures thread continuity through the root while keeping recent messages connected.
    // If count <= MAX_REFS, all references are indexed.
    const int MAX_REFS = 100;
    int count = (int)references->count();
    int lastNCount = min(MAX_REFS - 1, count - 1);
    int lastNStart = count - lastNCount;

    // Index first reference (thread root)
    if (count > 0) {
        String * firstRef = (String*)references->objectAtIndex(0);
        query.bind(3, firstRef->UTF8Characters());
        query.exec();
        query.reset(); // does not clear bindings 1 and 2! https://sqlite.org/c3ref/reset.html
    }

    // Index last N-1 references (most recent), skipping index 0 to avoid duplicate
    for (int i = max(1, lastNStart); i < count; i++) {
        String * address = (String*)references->objectAtIndex(i);
        // Skip null entries that could arise from malformed reference headers
        if (address == nullptr) {
            continue;
        }
        query.bind(3, address->UTF8Characters());
        query.exec();
        query.reset();
    }
}

void MailProcessor::upsertContacts(Message * message) {
    // As of SummerMail 1.7, we no longer keep around Contacts that you've never
    // sent email to. We actually never really did anything with these.
    if (!message->isSentByUser()) {
        return;
    }
    
    map<string, json> byEmail{};
    for (auto & c : message->to()) {
        if (c.count("email")) {
            byEmail[MailUtils::contactKeyForEmail(c["email"].get<string>())] = c;
        }
    }
    for (auto & c : message->cc()) {
        if (c.count("email")) {
            byEmail[MailUtils::contactKeyForEmail(c["email"].get<string>())] = c;
        }
    }
    for (auto & c : message->from()) {
        if (c.count("email")) {
            byEmail[MailUtils::contactKeyForEmail(c["email"].get<string>())] = c;
        }
    }
    
    // contactKeyForEmail returns "" for some emails. Toss out that item
    if (byEmail.count("")) {
        byEmail.erase("");
    }
    
    vector<string> emails{};
    for (auto const& imap: byEmail) {
        emails.push_back(imap.first);
    }
    
    if (emails.size() > 25) {
        // I think it's safe to say mass emails shouldn't create contacts.
        return;
    }
    
    {
        // Index contacts for autocomplete. We do this separately in a transaction that does not
        // emit any deltas, since the client doesn't need to be bothered with contacts changes.
        MailStoreTransaction transaction{store, "insertMessage:contacts"};

        Query query = Query().equal("email", emails).equal("source", CONTACT_SOURCE_MAIL);
        auto results = store->findAll<Contact>(query);
        
        // update refcounts of existing items if this is a sent message
        for (auto & result : results) {
            if (result->refs() < CONTACT_MAX_REFS) {
                result->incrementRefs();
                store->save(result.get());
            }
            byEmail.erase(result->email());
        }
        
        // insert remaining items (contacts not yet in the database)
        for (auto & result : byEmail) {
            string name = result.second.count("name") ? result.second["name"].get<string>() : "";
            string email = result.second.count("email") ? result.second["email"].get<string>() : "";

            // Older welcome messages used this sender label with the user's own
            // address. Keep filtering them during profile migration.
            if (name == "Mailspring Team" && email.find("@getmailspring.com") == string::npos) {
                continue;
            }

            auto c = make_shared<Contact>(result.first, message->accountId(), result.first, 0, CONTACT_SOURCE_MAIL);
            c->setName(name);
            c->incrementRefs();
            store->save(c.get());
        }
        
        store->unsafeEraseTransactionDeltas();
        transaction.commit();
    }
}


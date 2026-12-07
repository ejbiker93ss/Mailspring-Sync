#ifndef SmarterMailClient_hpp
#define SmarterMailClient_hpp

#include <memory>
#include <string>
#include <vector>

#include "json.hpp"
#include "MoveResult.hpp"

class Account;

struct SmarterMailPage {
    std::vector<nlohmann::json> messages;
    unsigned int totalCount = 0;
    bool hasTotalCount = false;
};

struct SmarterMailContactPage {
    std::vector<nlohmann::json> contacts;
    unsigned int totalCount = 0;
    bool hasTotalCount = false;
};

struct SmarterMailMessageBody {
    std::string mime;
    // Keep the readable API body when optional original-image recovery fails.
    std::string structuredMime;
    std::string recipientHeaders;
    std::string rawRecipientHeaders;
    nlohmann::json recipientFields;
    // Safe diagnostics for malformed upstream responses: field names, JSON
    // types, and collection/string sizes only. Never contains message text.
    std::string responseShape;
    std::vector<nlohmann::json> attachments;
    bool hasAttachments = false;
    uint32_t replyUid = 0;
    std::string replyFolder;
    std::string replyOwner;
};

class SmarterMailClient {
public:
    explicit SmarterMailClient(std::shared_ptr<Account> account);

    void validate();
    nlohmann::json taskOperation(const nlohmann::json & request);
    std::vector<nlohmann::json> folders();
    SmarterMailPage messages(const std::string & folder, unsigned int skip, unsigned int take,
                             const std::string & search = "");
    // Looks up the UIDs the server assigned to moved messages, in order. Zero
    // means no single row could be identified. Briefly retries while the
    // destination folder's index catches up with an accepted move.
    std::vector<uint32_t> findMovedMessageUIDs(const std::string & folder,
                                               const std::vector<MoveResult::Identity> & identities);
    SmarterMailMessageBody messageBody(const std::string & folder, uint32_t uid);
    std::string rawMessage(const std::string & folder, uint32_t uid);
    std::string attachmentBytes(const nlohmann::json & attachment,
                                const std::string & folder, uint32_t uid,
                                size_t index);
    std::string materializeInlineImageUrls(const std::string & html);
    void sendMessage(const nlohmann::json & payload);
    void uploadComposeAttachment(const std::string & guid, const std::string & filename,
                                 const std::string & contentType, const std::string & bytes);

    void markRead(const std::string & folder, const std::vector<uint32_t> & uids, bool read);
    void setFlagged(const std::string & folder, const std::vector<uint32_t> & uids, bool flagged);
    nlohmann::json move(const std::string & folder, const std::vector<uint32_t> & uids,
                        const std::string & destinationFolder);
    nlohmann::json remove(const std::string & folder, const std::vector<uint32_t> & uids, bool moveToDeleted = true);
    void createFolder(const std::string & path);
    void renameFolder(const std::string & oldPath, const std::string & newPath);
    void deleteFolder(const std::string & path);
    void importMime(const std::string & folder, const std::string & mime);

    // Calendar and contact calls intentionally mirror the payloads used by
    // SmarterMail's own web client. Do not replace these with DAV or guessed
    // endpoint variants; several supported builds return successful empty
    // responses for payloads that are only slightly different.
    std::vector<nlohmann::json> calendarSources();
    std::vector<nlohmann::json> calendarEvents(const std::vector<nlohmann::json> & sources);
    nlohmann::json calendarEventDetails(const std::string & owner,
                                        const std::string & calendarId,
                                        const std::string & eventId);
    nlohmann::json saveCalendarEvent(const std::string & owner,
                                     const std::string & calendarId,
                                     const std::string & eventId,
                                     const nlohmann::json & event);
    void deleteCalendarEvent(const std::string & owner,
                             const std::string & calendarId,
                             const std::string & eventId);

    std::vector<nlohmann::json> contactSources();
    SmarterMailContactPage contacts(const std::vector<nlohmann::json> & sources,
                                    unsigned int skip, unsigned int take,
                                    const std::string & query = "");
    nlohmann::json saveContact(const std::string & contactId,
                               const nlohmann::json & contact);
    void deleteContact(const std::string & sourceOwner,
                       const std::string & sourceId,
                       const std::string & contactId);

private:
    std::shared_ptr<Account> account;
    std::string baseUrl;
    long requestTimeout = 60;

    std::string accessToken();
    void authenticate();
    // Runs a request with the cached token, signing in again once if the server
    // rejects it. Another worker may already have replaced the rejected token.
    template<typename Request> auto withToken(Request request);
    nlohmann::json requestJSON(const std::string & path, const std::string & method = "GET",
                               const nlohmann::json & payload = nullptr, bool submittingMessage = false);
    std::string requestText(const std::string & path, const nlohmann::json & payload);
    std::string inlineAttachmentBytes(const std::string & relativeUrl);
    static void requireSuccess(const nlohmann::json & response, const std::string & operation);
};

#endif

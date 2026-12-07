//
//  SyncWorker.hpp
//  MailSync
//
//  Created by Ben Gotow on 6/15/17.
//  Copyright © 2017 Foundry 376. All rights reserved.
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the SummerMail-Sync package.
//

#ifndef SyncWorker_hpp
#define SyncWorker_hpp

#include <set>
#include <stdio.h>

#include <atomic>
#include <iostream>
#include <string>
#include <vector>
#include <MailCore/MailCore.h>

#include "Account.hpp"
#include "MailStore.hpp"
#include "MailProcessor.hpp"
#include "DeltaStream.hpp"
#include "Folder.hpp"

using namespace mailcore;

class SmarterMailClient;

class SyncWorker {
    IMAPSession session;
    
    MailStore * store;
    MailProcessor * processor;
    shared_ptr<spdlog::logger> logger;

    int unlinkPhase;
    std::atomic<bool> idleShouldReloop{false};
    int iterationsSinceLaunch;
    vector<string> idleFetchBodyIDs;
    std::mutex idleMtx;
    std::condition_variable idleCv;

public:
    
    shared_ptr<Account> account;

    SyncWorker(shared_ptr<Account> account);
    void configure();
    bool supportsIdle();

#pragma mark Foreground Worker

public:
    
    void idleInterrupt();
    void idleQueueBodiesToSync(vector<string> & ids);
    void idleCycleIteration();

    
#pragma mark Background Worker

public:
    
    bool syncNow();

    void markAllFoldersBusy();

    std::vector<std::shared_ptr<Folder>> syncFoldersAndLabels();

private:

    void waitForAPIWork();
    vector<shared_ptr<Folder>> syncMicrosoftGraphFolders();
    bool syncMicrosoftGraphMessages();
    void syncMicrosoftGraphMessageBody(Message * message);
    vector<shared_ptr<Folder>> syncSmarterMailFolders();
    bool syncSmarterMailMessages();
    void syncSmarterMailFolder(SmarterMailClient & client, Folder & folder, bool deepScan);
    // Returns how many rows were left alone because their move is still settling.
    unsigned int applySmarterMailRows(const vector<json> & rows, Folder & folder, time_t startedAt, set<uint32_t> & seen);
    void unlinkMissingSmarterMailMessages(Folder & folder, time_t startedAt, const set<uint32_t> & seen);
    void releaseExpiredSmarterMailMoves(Folder & folder);
    void restoreUnlinkedLocalDrafts();
    void hydrateSmarterMailMessages();
    void syncSmarterMailMessageBody(Message * message, bool background = false);
    
    void ensureRootSummerMailFolder(vector<string> containerFolderComponents, Array * remoteFolders);

    bool initialSyncFolderIncremental(Folder & folder, IMAPFolderStatus & remoteStatus);
        
    void syncFolderUIDRange(Folder & folder, Range range, bool heavyInitialRequest, vector<shared_ptr<Message>> * syncedMessages = nullptr);

    void syncFolderChangesViaCondstore(Folder & folder, IMAPFolderStatus & remoteStatus, bool mustSyncAll);

    void fetchRangeInFolder(String * folder, std::string folderId, Range range);

    void cleanMessageCache(Folder & folder);
    
    long long countBodiesDownloaded(Folder & folder);
    long long countBodiesNeeded(Folder & folder);
    time_t maxAgeForBodySync(Folder & folder);
    bool shouldCacheBodiesInFolder(Folder & folder);
    bool syncMessageBodies(Folder & folder, IMAPFolderStatus & remoteStatus);
    void syncMessageBody(Message * message);
};


#endif /* SyncWorker_hpp */

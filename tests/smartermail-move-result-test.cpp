#include "../MailSync/MoveResult.hpp"

#include <cassert>

int main() {
    using nlohmann::json;

    assert(MoveResult::mapped(json{{"destinationUIDs", {{"1", "101"}}}}, 1) == 101);
    assert(MoveResult::mapped(json::array({{{"uid", 2}, {"newUid", 102}}}), 2) == 102);
    assert(MoveResult::mapped(json{{"destinationUIDs", {101, 102}}}, 1) == 0);

    const std::vector<json> rows = {
        {{"uid", 101}, {"messageId", "<test@example.invalid>"}}
    };
    assert(MoveResult::newlyObserved(rows, {}, "test@example.invalid") == 101);
    assert(MoveResult::newlyObserved(rows, {101}, "test@example.invalid") == 0);
    assert(MoveResult::newlyObserved(rows, {}, "different@example.invalid") == 0);

    const std::string target = "<test@example.invalid> ";
    const std::vector<json> summaries = {
        {{"uid", 101}, {"subject", "Invoice"}},
        {{"uid", 102}, {"subject", "Invoice"}},
        {{"uid", 103}, {"subject", "Unrelated"}}
    };
    MoveResult::Identity invoice;
    invoice.subject = "Invoice";
    invoice.messageId = target;
    assert(MoveResult::movedMessageUID(summaries, invoice, [&](uint32_t uid) {
        assert(uid != 103);
        return uid == 102 ? target : std::string("<other@example.invalid> ");
    }) == 102);
    assert(MoveResult::movedMessageUID(summaries, invoice, [&](uint32_t) { return target; }) == 0);
    assert(MoveResult::movedMessageUID(summaries, invoice, [&](uint32_t) { return std::string(); }) == 0);
    assert(MoveResult::movedMessageUID(rows, invoice, [](uint32_t) {
        assert(false); return std::string();
    }) == 101);

    // Without a Message-ID, only one exact subject, date and sender identifies it.
    const auto noDetail = [](uint32_t) { assert(false); return std::string(); };
    const json dated = {{"uid", 201}, {"subject", "Invoice"}, {"internalDate", "2023-11-14T22:13:20Z"}, {"from", "Billing@example.invalid"}};
    MoveResult::Identity envelope;
    envelope.subject = "Invoice";
    envelope.date = 1700000000;
    envelope.from = "billing@example.invalid";
    assert(MoveResult::movedMessageUID({dated}, envelope, noDetail) == 201);
    auto twin = dated; twin["uid"] = 202;
    assert(MoveResult::movedMessageUID({dated, twin}, envelope, noDetail) == 0);
    twin["internalDate"] = "2023-11-14T17:13:20-06:00"; // an hour later
    assert(MoveResult::movedMessageUID({dated, twin}, envelope, noDetail) == 201);
    twin = dated; twin["uid"] = 202; twin["from"] = "someone@example.invalid";
    assert(MoveResult::movedMessageUID({dated, twin}, envelope, noDetail) == 201);

    assert(!MoveResult::isServerUID(0) && MoveResult::isServerUID(1));
    for (uint32_t offset = 0; offset < 5; ++offset) assert(!MoveResult::isServerUID(UINT32_MAX - offset));
    assert(MoveResult::pendingMoveUID != UINT32_MAX - 1 && MoveResult::pendingMoveUID != UINT32_MAX - 2);

    assert(MoveResult::sourceMayStillBeStale(100, 219));
    assert(!MoveResult::sourceMayStillBeStale(100, 220));
    assert(!MoveResult::sourceMayStillBeStale(0, 100));
}

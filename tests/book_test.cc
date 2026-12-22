#include "book/book.hpp"
#include "common/time.hpp"

#include <iostream>

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

transport::BusBookLevel Lvl(std::int64_t whole, std::uint64_t qty) {
    return transport::BusBookLevel{.price = {.whole = whole}, .qty = qty};
}

transport::BusBookUpdate Keyframe(std::string id, std::vector<transport::BusBookLevel> bids,
                                  std::vector<transport::BusBookLevel> asks) {
    return transport::BusBookUpdate{
        .component_id = std::move(id),
        .kind = transport::BusBookPatchKind::Keyframe,
        .bids = std::move(bids),
        .asks = std::move(asks),
    };
}

transport::BusBookUpdate Diff(std::string id, std::vector<transport::BusBookLevel> bids,
                              std::vector<transport::BusBookLevel> asks) {
    return transport::BusBookUpdate{
        .component_id = std::move(id),
        .kind = transport::BusBookPatchKind::Diff,
        .bids = std::move(bids),
        .asks = std::move(asks),
    };
}

void TestKeyframeSortsBestFirst() {
    transport::BusTick tick;
    tick.n_books = 1;
    tick.books.push_back(Keyframe("SPOT", {Lvl(10, 1), Lvl(12, 2)}, {Lvl(15, 4), Lvl(13, 3)}));
    tick.slots.push_back(transport::BusSlotTick{.slot_id = 1, .n_books = 0, .books = {}, .trades = {}});

    te::Books books;
    books.Apply(tick);
    const te::Book* book = books.Find(1, "SPOT");
    CHECK(book != nullptr);
    CHECK(book->bids.size() == 2);
    CHECK(book->bids[0].price.whole == 12);
    CHECK(book->bids[0].qty == 2);
    CHECK(book->asks[0].price.whole == 13);
    CHECK(book->asks[0].qty == 3);
}

void TestDiffUpdatesAndRemoves() {
    transport::BusTick first;
    first.slots.push_back(transport::BusSlotTick{
        .slot_id = 1,
        .n_books = 1,
        .books = {Keyframe("SPOT", {Lvl(10, 5)}, {Lvl(11, 7)})},
        .trades = {},
    });
    transport::BusTick second;
    second.slots.push_back(transport::BusSlotTick{
        .slot_id = 1,
        .n_books = 1,
        .books = {Diff("SPOT", {Lvl(10, 0), Lvl(9, 4)}, {Lvl(11, 2)})},
        .trades = {},
    });

    te::Books books;
    books.Apply(first);
    books.Apply(second);
    const te::Book* book = books.Find(1, "SPOT");
    CHECK(book != nullptr);
    CHECK(book->bids.size() == 1);
    CHECK(book->bids[0].price.whole == 9);
    CHECK(book->bids[0].qty == 4);
    CHECK(book->asks.size() == 1);
    CHECK(book->asks[0].qty == 2);
}

void TestSlotDiffDoesNotLeak() {
    transport::BusTick tick;
    tick.n_books = 1;
    tick.books.push_back(Keyframe("SPOT", {Lvl(10, 5)}, {Lvl(11, 1)}));
    tick.slots.push_back(transport::BusSlotTick{
        .slot_id = 1,
        .n_books = 1,
        .books = {Diff("SPOT", {Lvl(10, 1)}, {})},
        .trades = {},
    });
    tick.slots.push_back(transport::BusSlotTick{.slot_id = 2, .n_books = 0, .books = {}, .trades = {}});

    te::Books books;
    books.Apply(tick);
    const te::Book* a = books.Find(1, "SPOT");
    const te::Book* b = books.Find(2, "SPOT");
    CHECK(a != nullptr && b != nullptr);
    CHECK(a->bids[0].qty == 1);
    CHECK(b->bids[0].qty == 5);
}

void TestPrepareKeepsBookAddress() {
    te::Books books;
    const std::string ids[] = {"SPOT", "FUT"};
    books.Prepare(1, ids);
    const te::Book* spot = books.Find(1, "SPOT");
    CHECK(spot != nullptr);

    transport::BusTick tick;
    tick.slots.push_back(transport::BusSlotTick{
        .slot_id = 1,
        .n_books = 2,
        .books = {Keyframe("SPOT", {Lvl(10, 1)}, {Lvl(11, 1)}),
                  Keyframe("OTHER", {Lvl(1, 1)}, {Lvl(2, 1)})},
        .trades = {},
    });
    books.Apply(tick);
    CHECK(books.Find(1, "SPOT") == spot);
    CHECK(spot->bids.size() == 1);
    CHECK(books.Find(1, "OTHER") == nullptr);
    CHECK(books.Find(1, "FUT") != nullptr);
}

void TestLegacyTouchAgeUsesTickTime() {
    te::Books books;
    transport::BusTick tick;
    tick.pop_ts_ns = 100;
    tick.slots.push_back(
        {.slot_id = 1, .n_books = 1, .books = {Keyframe("F", {Lvl(9, 1)}, {Lvl(11, 1)})}, .trades = {}});
    books.Apply(tick);
    const auto* book = books.Find(1, "F");
    CHECK(book && book->bid_time_ns == tick.pop_ts_ns && book->ask_time_ns == tick.pop_ts_ns);
    CHECK(book && book->fresh(105, 5) && !book->fresh(99, 5));
    tick.pop_ts_ns = 110;
    tick.slots[0].books[0] = Diff("F", {Lvl(8, 5)}, {Lvl(11, 2)});
    books.Apply(tick);
    CHECK(book->bid_time_ns == 100 && book->ask_time_ns == 110 && !book->fresh(110, 5));
    CHECK(book->bid_update() == 100 && book->ask_update() == 110);
    tick.pop_ts_ns = 112;
    tick.slots[0].books[0] = Diff("F", {Lvl(9, 2)}, {});
    books.Apply(tick);
    CHECK(book->fresh(112, 5));
    tick.slots[0].books[0] = Diff("F", {}, {Lvl(11, 0)});
    books.Apply(tick);
    CHECK(!book->fresh(112, 5));
    tick.pop_ts_ns = 115;
    tick.slots[0].books[0] = Keyframe("F", {}, {Lvl(12, 1)});
    books.Apply(tick);
    CHECK(book->bids.empty() && !book->bid_time_ns && book->ask_time_ns == 115);
    CHECK(!book->bid_update() && book->ask_update() == 115);
}

void TestSameSourceTouchUpdates() {
    te::Books books;
    transport::BusTick tick;
    auto& slot = tick.slots.emplace_back();
    slot.slot_id = 1;
    slot.n_books = 1;
    const auto apply = [&](std::uint64_t now, transport::BusBookUpdate update) {
        tick.pop_ts_ns = now;
        update.source_ts_ns = 90;
        slot.books = {std::move(update)};
        books.Apply(tick);
    };
    apply(100, Keyframe("F", {Lvl(9, 2)}, {Lvl(11, 3), Lvl(12, 1)}));
    const auto& book = books.At(1).books.front();
    apply(101, Diff("F", {Lvl(9, 1)}, {Lvl(12, 2)}));
    CHECK(book.bid_update() == 101 && book.ask_update() == 100);
    apply(102, Diff("F", {}, {Lvl(11, 0)}));
    CHECK(book.bid_update() == 101 && book.ask_update() == 102);
    apply(103, Diff("F", {Lvl(9, 2)}, {Lvl(11, 3)}));
    CHECK(book.bid_update() == 103 && book.ask_update() == 103);
    apply(104, Keyframe("F", {Lvl(9, 2)}, {Lvl(11, 3), Lvl(12, 1)}));
    CHECK(book.bid_update() == 103 && book.ask_update() == 103);
    CHECK(book.bid_time_ns == 90 && book.ask_time_ns == 90 && !book.fresh(104, 10));
}

void TestOvernightDeliveryDoesNotRefreshQuotes() {
    constexpr auto start = te::kNanosecondsPerSecond;
    constexpr auto last_quote = start + 80'000'000;
    constexpr auto next_open = start + 8 * 3600 * te::kNanosecondsPerSecond;
    constexpr auto max_age = 60 * te::kNanosecondsPerSecond;
    te::Books books;
    transport::BusTick tick;
    tick.pop_ts_ns = next_open;
    tick.n_books = 1;
    tick.books = {Keyframe("F", {Lvl(9, 1)}, {Lvl(11, 1)})};
    tick.books.front().source_ts_ns = last_quote;
    auto& slot = tick.slots.emplace_back();
    slot.slot_id = 1;
    books.Apply(tick);
    const auto* book = books.Find(1, "F");
    CHECK(book != nullptr);
    if (!book) return;
    CHECK(book->bid_time_ns == last_quote && book->ask_time_ns == last_quote);
    CHECK(!book->fresh(next_open, max_age));

    tick.n_books = 0;
    tick.pop_ts_ns += 100'000'000;
    slot.n_books = 1;
    slot.books = {Diff("F", {Lvl(8, 2)}, {Lvl(11, 2)})};
    slot.books.front().source_ts_ns = next_open;
    books.Apply(tick);
    CHECK(book->bid_time_ns == last_quote && book->ask_time_ns == next_open);
    CHECK(!book->fresh(tick.pop_ts_ns, max_age));

    tick.pop_ts_ns += 100'000'000;
    slot.books = {Diff("F", {Lvl(9, 2)}, {})};
    slot.books.front().source_ts_ns = next_open + 100'000'000;
    books.Apply(tick);
    CHECK(book->bid_time_ns == next_open + 100'000'000 && book->ask_time_ns == next_open);
    CHECK(book->fresh(tick.pop_ts_ns, max_age));
}

void TestSourceKeyframeAndReseed() {
    te::Books books;
    transport::BusTick tick;
    tick.pop_ts_ns = 100;
    auto& slot = tick.slots.emplace_back();
    slot.slot_id = 1;
    slot.n_books = 1;
    slot.books = {Keyframe("F", {Lvl(9, 1)}, {Lvl(11, 1)})};
    auto& update = slot.books.front();
    update.source_ts_ns = 0;
    books.Apply(tick);
    auto& book = books.At(1).books.front();
    CHECK(book.bid_time_ns == 0 && book.ask_time_ns == 0);

    book.reseed_pending = true;
    tick.pop_ts_ns = 200;
    update.source_ts_ns = 150;
    update.bids.front().qty = 2;
    books.Apply(tick);
    CHECK(book.bid_time_ns == 150 && book.ask_time_ns == 0);
    CHECK(book.bid_update() == 200 && book.ask_update() == 100);

    tick.pop_ts_ns = 300;
    update.source_ts_ns = 250;
    books.Apply(tick);
    CHECK(book.bid_time_ns == 250 && book.ask_time_ns == 250);
    CHECK(book.bid_update() == 300 && book.ask_update() == 300);
}

void TestIgnoresStoragePastLivePrefix() {
    transport::BusTick tick;
    tick.n_books = 0;
    tick.books.push_back(Keyframe("SPOT", {Lvl(10, 5)}, {Lvl(11, 1)}));
    tick.slots.push_back(
        transport::BusSlotTick{.slot_id = 1, .n_books = 0, .books = {}, .trades = {}});

    te::Books books;
    books.Apply(tick);
    CHECK(books.Find(1, "SPOT") == nullptr);
}

void TestBookLookupSurvivesGrowthDropAndRebind() {
    constexpr int expiry = 20260615;
    te::Books books;
    transport::BusTick tick;
    auto& slot = tick.slots.emplace_back();
    slot.slot_id = 1;
    slot.books.push_back(Keyframe("option", {Lvl(7, 1)}, {Lvl(8, 1)}));
    slot.books.push_back(Keyframe("future", {Lvl(99, 1)}, {Lvl(101, 1)}));
    slot.n_books = 2;
    books.Apply(tick);
    const te::LegDesc legs[] = {
        {"option", 1, te::LegKind::Call, expiry, 100},
        {"future", 1, te::LegKind::Future, expiry, 0},
    };
    books.Bind(1, legs);
    CHECK(te::FindQuote(*books.chain(1), expiry, 100, true).option == books.Find(1, "option"));

    slot.books.clear();
    for (int i = 0; i < 128; ++i) {
        slot.books.push_back(Keyframe("added-" + std::to_string(i), {Lvl(8, 1)}, {}));
    }
    slot.n_books = slot.books.size();
    books.Apply(tick);
    CHECK(books.Find(1, "added-127") != nullptr && books.Find(1, "option") != nullptr);
    CHECK(books.Drop(1, "option") && !books.Drop(1, "option") && books.Find(1, "option") == nullptr);
    slot.books = {Diff("future", {Lvl(99, 3)}, {}), Keyframe("option", {Lvl(9, 1)}, {Lvl(10, 1)})};
    slot.n_books = 2;
    books.Apply(tick);
    books.Bind(1, legs);
    const auto quote = te::FindQuote(*books.chain(1), expiry, 100, true);
    CHECK(quote.future && quote.future == books.Find(1, "future") && quote.future->bids.front().qty == 3);
    CHECK(quote.option && quote.option == books.Find(1, "option") && quote.option->bids.front().price.whole == 9);
}

void TestBatchDropPreservesSlotsAndQuotes() {
    te::Books books;
    const std::string ids[] = {"expired-a", "future", "expired-b", "option"};
    books.Prepare(2, ids);

    transport::BusTick tick;
    tick.pop_ts_ns = 123;
    tick.books = {Keyframe("expired-a", {Lvl(1, 1)}, {}), Keyframe("future", {Lvl(99, 3)}, {Lvl(101, 2)}),
                  Keyframe("expired-b", {Lvl(2, 1)}, {}), Keyframe("option", {Lvl(8, 4)}, {Lvl(9, 5)})};
    tick.n_books = tick.books.size();
    tick.slots.resize(2);
    tick.slots[0].slot_id = 1;
    tick.slots[1].slot_id = 2;
    books.Apply(tick);

    const std::unordered_set<std::string> expired{"expired-a", "expired-b", "unknown"};
    books.DropMany(expired);
    books.DropMany(expired);
    constexpr int expiry = 20260615;
    const te::LegDesc legs[] = {
        {"future", 1, te::LegKind::Future, expiry, 0},
        {"option", 1, te::LegKind::Call, expiry, 100},
    };
    for (const auto& slot : books.slots()) {
        CHECK(slot.books.size() == 2);
        CHECK(books.Find(slot.slot_id, "expired-a") == nullptr);
        CHECK(books.Find(slot.slot_id, "expired-b") == nullptr);
        if (slot.books.size() != 2) continue;
        CHECK(slot.books[0].component_id == "future" && slot.books[1].component_id == "option");
        books.Bind(slot.slot_id, legs);
        const auto quote = te::FindQuote(*books.chain(slot.slot_id), expiry, 100, true);
        CHECK(quote.future == &slot.books[0] && quote.option == &slot.books[1]);
        CHECK(slot.books[0].bids.front().qty == 3 && slot.books[0].asks.front().qty == 2);
        CHECK(slot.books[1].bids.front().price.whole == 8 && slot.books[1].fresh(123, 0));
    }
    tick.books = {Keyframe("expired-b", {Lvl(3, 7)}, {})};
    tick.n_books = 1;
    books.Apply(tick);
    const auto* added = books.Find(1, "expired-b");
    CHECK(added && added->bids.front().qty == 7 && added->bids.front().price.whole == 3);
    CHECK(books.Find(2, "expired-b") == nullptr); // A prepared slot still rejects new books.
}

}  // namespace

int main() {
    TestKeyframeSortsBestFirst();
    TestDiffUpdatesAndRemoves();
    TestSlotDiffDoesNotLeak();
    TestPrepareKeepsBookAddress();
    TestIgnoresStoragePastLivePrefix();
    TestLegacyTouchAgeUsesTickTime();
    TestSameSourceTouchUpdates();
    TestOvernightDeliveryDoesNotRefreshQuotes();
    TestSourceKeyframeAndReseed();
    TestBookLookupSurvivesGrowthDropAndRebind();
    TestBatchDropPreservesSlotsAndQuotes();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}

#include "book/book.hpp"

#include "transport/bus_framing.hpp"
#include "transport/shm_queue.hpp"
#include "transport/spsc_bus.hpp"

#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

void TestTickRoundTrip() {
    const std::string suffix = std::to_string(::getpid());
    auto out = transport::CreateShmQueue("/te-bus-test-" + suffix + "-out");
    CHECK(out.has_value());
    if (!out) {
        return;
    }

    transport::BusTick sent;
    sent.pop_ts_ns = 42;
    sent.n_books = 1;
    sent.books.push_back(transport::BusBookUpdate{
        .component_id = "SPOT",
        .kind = transport::BusBookPatchKind::Keyframe,
        .bids = {{.price = {.whole = 10}, .qty = 3}},
        .asks = {{.price = {.whole = 11}, .qty = 4}},
    });
    sent.slots.push_back(transport::BusSlotTick{
        .slot_id = 1,
        .n_books = 0,
        .books = {},
        .trades = {transport::BusTrade{
            .client_order_id = 7,
            .exec_type = transport::BusExecType::Fill,
            .component_id = "SPOT",
            .price = {.whole = 11},
            .qty = 1,
            .leaves = 0,
        }},
    });

    std::vector<std::uint8_t> bytes;
    transport::EncodeBusTickInto(sent, bytes);
    transport::SpscBus writer(out->get());
    CHECK(writer.TrySend(transport::BusMsgType::Tick, bytes));

    transport::SpscBus reader(out->get());
    transport::BusMsgType type{};
    std::vector<std::uint8_t> payload;
    CHECK(reader.TryRecv(type, payload) == transport::BusRecvResult::Message);
    CHECK(type == transport::BusMsgType::Tick);

    transport::BusTick got;
    CHECK(transport::DecodeBusTick(payload.data(), payload.size(), got));
    CHECK(got.pop_ts_ns == 42);
    CHECK(got.slots.size() == 1);
    CHECK(got.slots[0].trades.size() == 1);
    CHECK(got.slots[0].trades[0].client_order_id == 7);

    te::Books books;
    books.Apply(got);
    const te::Book* book = books.Find(1, "SPOT");
    CHECK(book != nullptr);
    CHECK(book->bids.size() == 1);
    CHECK(book->bids[0].qty == 3);
    CHECK(book->asks[0].price.whole == 11);
}

}  // namespace

int main() {
    TestTickRoundTrip();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}

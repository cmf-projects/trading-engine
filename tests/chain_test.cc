#include "book/book.hpp"

#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(cond) Check(static_cast<bool>(cond), #cond, __LINE__)

transport::BusComponent Component(std::string id, transport::BusAssetRole role, std::string sec) {
    return transport::BusComponent{
        .component_id = std::move(id),
        .role = role,
        .dataset_path = "data",
        .class_code = "XEUR",
        .sec_code = std::move(sec),
        .tick_size = "0.0001",
    };
}

void TestBindsOnceFromOpen() {
    const std::optional<te::LegDesc> spot = te::DescribeComponent(
        Component("SPOT", transport::BusAssetRole::Spot, "EURUSD"));
    const std::optional<te::LegDesc> future = te::DescribeComponent(
        Component("FUT", transport::BusAssetRole::Future, "FCEU SI 20260615"));
    const std::optional<te::LegDesc> call = te::DescribeComponent(
        Component("C100", transport::BusAssetRole::Option, "EUCO SI 20260615 C 1.105"));
    const std::optional<te::LegDesc> put = te::DescribeComponent(
        Component("P110", transport::BusAssetRole::Option, "EUCO SI 20260914 P 1.110"));
    CHECK(spot.has_value() && spot->kind == te::LegKind::Spot);
    CHECK(future.has_value() && future->expiry == 20260615 && future->kind == te::LegKind::Future);
    CHECK(call.has_value() && call->kind == te::LegKind::Call && call->strike == 1.105);
    CHECK(put.has_value() && put->kind == te::LegKind::Put && put->expiry == 20260914);
    CHECK(!te::DescribeComponent(Component("OPT", transport::BusAssetRole::Option, "SBER")).has_value());

    te::Books books;
    const std::string ids[] = {"SPOT", "FUT", "C100", "P110"};
    books.Prepare(1, ids);
    const te::Book* future_book = books.Find(1, "FUT");
    const te::LegDesc legs[] = {*spot, *future, *call, *put};
    books.Bind(1, legs);
    const te::Chain* chain = books.chain(1);
    CHECK(chain != nullptr);

    transport::BusTick tick;
    tick.slots.push_back(transport::BusSlotTick{
        .slot_id = 1,
        .n_books = 1,
        .books = {transport::BusBookUpdate{.component_id = "FUT",
                                           .kind = transport::BusBookPatchKind::Keyframe,
                                           .bids = {transport::BusBookLevel{.price = {.whole = 1}, .qty = 2}},
                                           .asks = {}}},
        .trades = {},
    });
    books.Apply(tick);
    CHECK(books.Find(1, "FUT") == future_book);
    CHECK(chain->spot == books.Find(1, "SPOT"));
    CHECK(chain->expiries.size() == 2);
    CHECK(chain->expiries[0].future == future_book);
    CHECK(chain->expiries[0].future->bids.size() == 1);
    CHECK(chain->expiries[0].strikes.size() == 1);
    CHECK(chain->expiries[0].strikes[0].call == books.Find(1, "C100"));
    CHECK(chain->expiries[1].strikes[0].put == books.Find(1, "P110"));
}

void TestGroupsStrikesUnderOneFuture() {
    te::Book spot;
    te::Book future;
    te::Book call_low;
    te::Book put_low;
    te::Book call_high;
    te::Book later_future;
    te::Book later_call;
    te::Book extra_spot;
    const te::Leg legs[] = {
        {&extra_spot, 0.01, te::LegKind::Spot, 0, 0},
        {&call_high, 0.01, te::LegKind::Call, 20260615, 110},
        {&spot, 0.01, te::LegKind::Spot, 0, 0},
        {&put_low, 0.01, te::LegKind::Put, 20260615, 100},
        {&later_call, 0.01, te::LegKind::Call, 20260914, 100},
        {&future, 0.01, te::LegKind::Future, 20260615, 0},
        {&call_low, 0.01, te::LegKind::Call, 20260615, 100},
        {&later_future, 0.01, te::LegKind::Future, 20260914, 0},
        {&future, 0.02, te::LegKind::Future, 20260615, 0},
    };
    const te::Chain chain = te::BuildChain(legs);
    CHECK(chain.spot == &extra_spot);
    CHECK(chain.expiries.size() == 2);
    CHECK(chain.expiries[0].expiry == 20260615);
    CHECK(chain.expiries[0].future == &future);
    CHECK(chain.expiries[0].future_tick == 0.01);
    CHECK(chain.expiries[0].strikes.size() == 2);
    CHECK(chain.expiries[0].strikes[0].strike == 100);
    CHECK(chain.expiries[0].strikes[0].call == &call_low);
    CHECK(chain.expiries[0].strikes[0].put == &put_low);
    CHECK(chain.expiries[0].strikes[1].strike == 110);
    CHECK(chain.expiries[0].strikes[1].call == &call_high);
    CHECK(chain.expiries[1].expiry == 20260914);
    CHECK(chain.expiries[1].future == &later_future);
    CHECK(chain.expiries[1].strikes.size() == 1);

    const te::ChainQuote quote = te::FindQuote(chain, 20260615, 100, true);
    CHECK(quote.future == &future);
    CHECK(quote.option == &call_low);
    const te::ChainQuote only = te::FindQuote(chain, 0, 100, true);
    CHECK(only.future == nullptr);
}

void TestDifferentExpiriesStayApart() {
    te::Book future;
    te::Book call;
    const te::Leg legs[] = {
        {&future, 0.0001, te::LegKind::Future, 20260615, 0},
        {&call, 0.0001, te::LegKind::Call, 20260410, 1.10},
    };
    const te::Chain chain = te::BuildChain(legs);
    CHECK(chain.expiries.size() == 2);
    CHECK(chain.expiries[0].expiry == 20260410);
    CHECK(chain.expiries[0].future == nullptr);
    CHECK(chain.expiries[0].strikes.size() == 1);
    CHECK(chain.expiries[1].future == &future);
    CHECK(chain.expiries[1].strikes.empty());
}

void TestNearestFutureIgnoresBookOrder() {
    te::Book early, late, option;
    te::Leg legs[] = {
        {&late, 0.01, te::LegKind::Future, 20260617, 0},
        {&option, 0.01, te::LegKind::Call, 20260616, 100},
        {&early, 0.02, te::LegKind::Future, 20260615, 0},
    };
    for (int i = 0; i < 2; ++i) {
        const auto chain = te::BuildChain(legs, true);
        CHECK(chain.expiries.at(0).future == &early);
        CHECK(chain.expiries.at(0).future_tick == 0.02);
        CHECK(chain.expiries.at(0).future_expiry == 20260615);
        std::swap(legs[0], legs[2]);
    }
}

void TestThreeDayPair() {
    te::Book future;
    te::Book call;
    const te::Leg legs[] = {
        {&call, 0.0001, te::LegKind::Call, 20260612, 1.10},
        {&future, 0.0001, te::LegKind::Future, 20260615, 0},
    };
    const te::Chain chain = te::BuildChain(legs);
    CHECK(chain.expiries.size() == 1);
    CHECK(chain.expiries[0].expiry == 20260615);
    CHECK(chain.expiries[0].future == &future);
    CHECK(chain.expiries[0].strikes.size() == 1);
    CHECK(chain.expiries[0].strikes[0].call == &call);
    CHECK(std::abs(te::CalendarDays(20260615) - te::CalendarDays(20260612)) <= 3);
}

}  // namespace

int main() {
    TestBindsOnceFromOpen();
    TestGroupsStrikesUnderOneFuture();
    TestDifferentExpiriesStayApart();
    TestNearestFutureIgnoresBookOrder();
    TestThreeDayPair();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}

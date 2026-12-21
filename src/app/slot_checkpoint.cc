#include "app/slot_checkpoint.hpp"

#include "config/config_table.hpp"
#include "estimator/checkpoint.hpp"

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>
#include <unistd.h>

namespace te {
namespace {
using checkpoint::Archive;

void MatchSettings(Archive& ar, const Config& cfg) {
    // Use the effective selected catalog, including per-horizon coefficients,
    // training bounds and gap policy. Segment paths may legitimately change.
    auto table = detail::ConfigTable(cfg);
    auto& settings = *table["estimator"].as_table();
    for (auto key : {"start", "checkpoint_in", "checkpoint_out"}) settings.erase(key);
    std::ostringstream parameters, calendar;
    parameters << settings;
    calendar << *table["market_time"].as_table();
    ar.Match("estimator_toml", parameters.str());
    ar.Match("market_time_toml", calendar.str());
    ar.Match("class_code", cfg.class_code);
    ar.Match("sec_code", cfg.sec_code);
    ar.Match("tick_size", cfg.tick_size);
    ar.Match("md_lag_ns", cfg.md_lag_ns);
    ar.Match("delta_ns", cfg.delta_ns);
    ar.Match("step_ns", cfg.step_ns);
}

struct SavedLevel {
    Level level;
    void Checkpoint(Archive& ar) {
        ar.Field("whole", level.price.whole);
        ar.Field("frac", level.price.frac);
        ar.Field("qty", level.qty);
        ar.Require(level.qty > 0, "empty price level");
    }
};

void BookSide(Archive ar, std::vector<Level>& levels, std::optional<std::uint64_t>& time) {
    std::vector<SavedLevel> data;
    if (!ar.Loading()) {
        for (const auto& level : levels) data.push_back({level});
    }
    ar.Field("levels", data);
    ar.Field("time", time);
    ar.Require(time.has_value() == !data.empty() && (!time || *time <= ar.Time()), "invalid quote time");
    if (ar.Loading()) {
        for (const auto& row : data) levels.push_back(row.level);
    }
}

struct SavedBook {
    Book book;
    void Checkpoint(Archive& ar) {
        ar.Field("component_id", book.component_id);
        ar.Require(!book.component_id.empty(), "empty component id");
        BookSide(ar.Object("bids"), book.bids, book.bid_time_ns);
        BookSide(ar.Object("asks"), book.asks, book.ask_time_ns);
    }
};

void WriteTemporary(std::string& path, const std::string& text) {
    const int fd = mkstemp(path.data());
    if (fd < 0) {
        const int error = errno;
        path.clear();
        throw std::system_error(error, std::generic_category(), "create estimator checkpoint");
    }
    std::size_t offset = 0;
    while (offset < text.size()) {
        const auto n = write(fd, text.data() + offset, text.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            const int error = n < 0 ? errno : EIO;
            close(fd);
            throw std::system_error(error, std::generic_category(), "write estimator checkpoint");
        }
        offset += n;
    }
    if (close(fd) != 0) throw std::system_error(errno, std::generic_category(), "close estimator checkpoint");
}
}  // namespace

SlotCheckpoint::~SlotCheckpoint() {
    if (!temporary_.empty()) unlink(temporary_.c_str());
}

void SlotCheckpoint::Restore(EstimatorFeed& feed, Books& books) {
    if (cfg_.estimator.start != "resume") return;
    const auto& file = cfg_.estimator.checkpoint_in;
    std::ifstream input(file);
    if (!input) throw std::runtime_error("cannot open estimator checkpoint " + file);
    auto ar = Archive::Parse(std::string(std::istreambuf_iterator<char>(input), {}));
    MatchSettings(ar, cfg_);
    // Checkpoints from venues predating the opt-in mode use change-only patches.
    if (ar.Has("source_snapshot_keyframes")) ar.Field("source_snapshot_keyframes", source_snapshot_keyframes_);
    if (ar.Has("source_timestamps")) ar.Field("source_timestamps", source_timestamps_);
    std::vector<SavedBook> saved;
    ar.Field("books", saved);
    std::vector<std::string> ids;
    for (const auto& row : saved) ids.push_back(row.book.component_id);
    books.Prepare(cfg_.slot_id, ids);
    auto& slot = books.At(cfg_.slot_id);
    slot.prepared = false;  // Later contracts can still appear in the research feed.
    ar.Require(slot.books.size() == saved.size(), "duplicate component id");
    const auto tick = std::stod(cfg_.tick_size);
    for (std::size_t i = 0; i < saved.size(); ++i) {
        auto& book = slot.books[i];
        book = std::move(saved[i].book);
        // A source keyframe always represents an observation, even at a segment boundary.
        book.reseed_pending = !source_snapshot_keyframes_;
        if (const auto leg = DescribeEncoded(book.component_id, tick)) {
            if (leg->kind == LegKind::Future) check_futures_ = true;
            else if (cfg_.estimator.target == "iv") check_options_ = true;
        }
    }
    auto state = ar.Object("feed");
    feed.Checkpoint(state, slot);
    last_tick_ = ar.Time();
}

void SlotCheckpoint::SetFeedMode(bool source_keyframes, bool source_timestamps) {
    if (last_tick_ && source_keyframes != source_snapshot_keyframes_)
        throw std::runtime_error("estimator checkpoint incompatible with venue source_snapshot_keyframes");
    if (last_tick_ && source_timestamps != source_timestamps_)
        throw std::runtime_error("estimator checkpoint incompatible with venue source_timestamps");
    source_snapshot_keyframes_ = source_keyframes;
    source_timestamps_ = source_timestamps;
}

bool SlotCheckpoint::CheckFrame(const SlotBooks& books, const transport::BusTick& tick,
                                const transport::BusSlotTick& frame) {
    if (last_tick_ && tick.pop_ts_ns < *last_tick_)
        throw std::runtime_error("estimator checkpoint is from the future");
    // A diff can introduce a late contract. For a fresh seed verify continuity
    // of each represented instrument class with the saved universe.
    struct Overlap { bool incoming = false, common = false; };
    Overlap futures, options;
    const auto tick_size = std::stod(cfg_.tick_size);
    auto group = [&](const std::string& id) -> Overlap* {
        const auto leg = DescribeEncoded(id, tick_size);
        if (!leg) return nullptr;
        if (leg->kind == LegKind::Future) return check_futures_ ? &futures : nullptr;
        return check_options_ ? &options : nullptr;
    };
    auto check = [&](const auto& batch) {
        for (std::size_t i = 0; i < batch.n_books; ++i) {
            const auto& update = batch.books.at(i);
            if (auto* kind = group(update.component_id)) {
                if (books.Find(update.component_id)) kind->common = true;
                if (update.kind != transport::BusBookPatchKind::Diff) kind->incoming = true;
            }
        }
    };
    check(tick);
    check(frame);
    for (const auto& kind : {futures, options})
        if (kind.incoming && !kind.common)
            throw std::runtime_error("estimator checkpoint incompatible with incoming contracts");
    if (futures.common) check_futures_ = false;
    if (options.common) check_options_ = false;
    return std::exchange(last_tick_, std::nullopt) == tick.pop_ts_ns;
}

void SlotCheckpoint::Stage(EstimatorFeed& feed, const SlotBooks* books, std::uint64_t now) {
    const auto& path = cfg_.estimator.checkpoint_out;
    if (path.empty()) return;
    if (!books) throw std::runtime_error("cannot checkpoint an empty estimator session");
    auto ar = Archive::Create(now);
    MatchSettings(ar, cfg_);
    ar.Field("source_snapshot_keyframes", source_snapshot_keyframes_);
    ar.Field("source_timestamps", source_timestamps_);
    std::vector<SavedBook> saved;
    for (const auto& book : books->books) saved.push_back({book});
    ar.Field("books", saved);
    auto state = ar.Object("feed");
    feed.Checkpoint(state, *books);
    const auto directory = std::filesystem::path(path).parent_path();
    if (!directory.empty()) std::filesystem::create_directories(directory);
    const auto text = ar.Dump();
    temporary_ = path + ".tmp.XXXXXX";
    WriteTemporary(temporary_, text);
}

void SlotCheckpoint::Publish() {
    if (temporary_.empty()) return;
    std::filesystem::rename(temporary_, cfg_.estimator.checkpoint_out);
    temporary_.clear();
}

}  // namespace te

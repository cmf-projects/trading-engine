#include "estimator/checkpoint.hpp"

namespace te::checkpoint {
namespace {

// A v1 reader ignores new fields and would interpret source times as delivery times.
constexpr int FormatVersion(bool source_timestamps) {
    return source_timestamps ? 2 : 1;
}

// Detect accidental edits or truncation, including changes to contract IDs.
// The input file is a trusted local artifact, not an authenticated message.
std::uint64_t Checksum(json_object* root) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : std::string_view(json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN)))
        hash = (hash ^ c) * 1099511628211ULL;
    return hash;
}

}  // namespace

Archive Archive::Create(std::uint64_t time, bool source_timestamps) {
    Owner root(json_object_new_object(), json_object_put);
    Archive ar(root, root.get(), false, time, "slot");
    ar.Match("version", FormatVersion(source_timestamps));
    ar.Field("last_tick_ns", time);
    if (source_timestamps) ar.Field("source_timestamps", source_timestamps);
    return ar;
}

Archive Archive::Parse(std::string_view input) {
    if (input.size() > std::numeric_limits<int>::max())
        throw std::runtime_error("estimator checkpoint too large");
    std::unique_ptr<json_tokener, decltype(&json_tokener_free)> parser(json_tokener_new(), json_tokener_free);
    json_tokener_set_flags(parser.get(), JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    Owner root(json_tokener_parse_ex(parser.get(), input.data(), static_cast<int>(input.size())), json_object_put);
    Archive ar(root, root.get(), true, 0, "slot");
    ar.Require(root && json_tokener_get_error(parser.get()) == json_tokener_success &&
               json_tokener_get_parse_end(parser.get()) == input.size(), "invalid JSON");
    ar.Type(json_type_object);
    ar.Match("version", FormatVersion(ar.SourceTimestamps()));
    ar.Field("last_tick_ns", ar.time_);
    std::uint64_t checksum;
    ar.Field("checksum", checksum);
    json_object_object_del(root.get(), "checksum");
    ar.Require(checksum == Checksum(root.get()), "checksum mismatch");
    return ar;
}

bool Archive::SourceTimestamps() {
    Require(Loading(), "expected checkpoint reader");
    bool enabled = false;
    if (Has("source_timestamps")) Field("source_timestamps", enabled);
    return enabled;
}

std::string Archive::Dump() const {
    auto root = root_.get();
    const auto checksum = Checksum(root);
    json_object_object_add(root, "checksum", json_object_new_uint64(checksum));
    std::string output(json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN));
    json_object_object_del(root, "checksum");
    return output;
}

Archive Archive::Child(const char* key) {
    Archive child(root_, nullptr, loading_, time_, path_ + "." + key);
    if (loading_) child.Require(json_object_object_get_ex(node_, key, &child.node_), "missing field");
    else {
        child.Require(!json_object_object_get_ex(node_, key, nullptr), "duplicate field");
        child.parent_ = node_;
        child.key_ = key;
    }
    return child;
}

Archive Archive::Element(std::size_t index) {
    Archive child(root_, nullptr, loading_, time_, path_ + "[" + std::to_string(index) + "]");
    if (loading_) child.node_ = json_object_array_get_idx(node_, index);
    else child.parent_ = node_;
    return child;
}

void Archive::Set(json_object* value) {
    node_ = value;
    const int rc = key_ ? json_object_object_add(parent_, key_, value) : json_object_array_add(parent_, value);
    Require(rc == 0, "cannot append JSON value");
}

void Archive::ObjectValue() {
    if (loading_) Type(json_type_object);
    else Set(json_object_new_object());
}

std::size_t Archive::Array(std::size_t size) {
    if (loading_) {
        Type(json_type_array);
        return json_object_array_length(node_);
    }
    Set(json_object_new_array());
    return size;
}

void Archive::Value(bool& value) {
    if (loading_) {
        Type(json_type_boolean);
        value = json_object_get_boolean(node_);
    } else Set(json_object_new_boolean(value));
}

void Archive::Value(std::string& value) {
    if (loading_) {
        Type(json_type_string);
        value.assign(json_object_get_string(node_), json_object_get_string_len(node_));
    } else {
        Require(value.size() <= std::numeric_limits<int>::max(), "string too large");
        Set(json_object_new_string_len(value.data(), static_cast<int>(value.size())));
    }
}

void Archive::Value(double& value) {
    if (loading_) {
        Type(json_type_double);
        value = json_object_get_double(node_);
    }
    Require(std::isfinite(value), "nonfinite number");
    if (!loading_) Set(json_object_new_double(value));
}

void Archive::Value(long double& value) {
    // Decimal strings preserve extended precision in rolling sums.
    std::string text;
    if (!loading_) {
        char buf[128];
        const auto result = std::to_chars(buf, buf + sizeof(buf), value);
        Require(result.ec == std::errc{}, "cannot encode number");
        text.assign(buf, result.ptr);
    }
    Value(text);
    if (loading_) {
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, value);
        Require(result.ec == std::errc{} && result.ptr == end, "invalid number");
    }
    Require(std::isfinite(value), "nonfinite number");
}

}  // namespace te::checkpoint

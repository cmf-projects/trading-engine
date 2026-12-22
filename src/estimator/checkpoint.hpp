#pragma once

#include <json-c/json.h>

#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace te::checkpoint {

// A view into one slot snapshot. Use the same field list for both directions.
// Restore into a fresh slot. Any error invalidates the entire slot.
class Archive {
public:
    static Archive Create(std::uint64_t time, bool source_timestamps = false);
    static Archive Parse(std::string_view input);
    std::string Dump() const;
    bool Loading() const { return loading_; }
    std::uint64_t Time() const { return time_; }
    bool SourceTimestamps();
    bool Has(const char* key) const { return json_object_object_get_ex(node_, key, nullptr); }
    std::size_t ArraySize(const char* key) {
        Require(Loading(), "expected checkpoint reader");
        return Child(key).Array(0);
    }

    void Require(bool ok, const std::string& message) const {
        if (!ok) throw std::runtime_error("estimator checkpoint " + path_ + ": " + message);
    }
    Archive Object(const char* key) {
        auto child = Child(key);
        child.ObjectValue();
        return child;
    }

    template<class T>
    void Field(const char* key, T& value) {
        auto child = Child(key);
        child.Value(value);
    }

    template<class T>
    void Match(const char* key, const T& expected) {
        auto value = expected;
        Field(key, value);
        Require(value == expected, std::string("incompatible ") + key);
    }

private:
    using Owner = std::shared_ptr<json_object>;
    Owner root_;
    json_object* node_;
    bool loading_;
    std::uint64_t time_;
    std::string path_;
    // For writing a child, its parent takes ownership on first assignment.
    json_object* parent_ = nullptr;
    const char* key_ = nullptr;

    Archive(Owner root, json_object* node, bool loading, std::uint64_t time, std::string path)
        : root_(std::move(root)), node_(node), loading_(loading), time_(time), path_(std::move(path)) {}
    Archive Child(const char* key);
    Archive Element(std::size_t index);
    void Set(json_object* value);
    void ObjectValue();
    std::size_t Array(std::size_t size);
    void Type(json_type type) const { Require(json_object_is_type(node_, type), "invalid type"); }

    void Value(bool& value);
    void Value(std::string& value);
    void Value(double& value);
    void Value(long double& value);

    template<std::integral T>
    void Value(T& value) {
        if (loading_) {
            Type(json_type_int);
            const auto s = std::string_view(json_object_get_string(node_));
            auto result = std::from_chars(s.data(), s.data() + s.size(), value);
            Require(result.ec == std::errc{} && result.ptr == s.data() + s.size(), "integer out of range");
        } else if constexpr (std::is_unsigned_v<T>) Set(json_object_new_uint64(value));
        else Set(json_object_new_int64(value));
    }

    template<class T> requires std::is_enum_v<T>
    void Value(T& value) {
        std::underlying_type_t<T> n = loading_ ? 0 : std::to_underlying(value);
        Value(n);
        if (loading_) value = static_cast<T>(n);
    }

    template<class T>
    void Value(std::optional<T>& value) {
        if (loading_) {
            if (!node_) { value.reset(); return; }
            value.emplace();
        } else if (!value) {
            Set(nullptr);
            return;
        }
        Value(*value);
    }

    template<class A, class B>
    void Value(std::pair<A, B>& value) {
        Require(Array(2) == 2, "expected pair");
        Element(0).Value(value.first);
        Element(1).Value(value.second);
    }

    template<class T, std::size_t N>
    void Value(std::array<T, N>& value) {
        Require(Array(N) == N, "invalid fixed array length");
        for (std::size_t i = 0; i < N; ++i) Element(i).Value(value[i]);
    }

    template<class T> void Value(std::vector<T>& value) { Sequence(value); }
    template<class T> void Value(std::deque<T>& value) { Sequence(value); }
    template<class T>
    void Sequence(T& value) {
        auto size = Array(value.size());
        if (loading_) value.resize(size);
        for (std::size_t i = 0; i < size; ++i) Element(i).Value(value[i]);
    }

    template<class K, class V> void Value(std::map<K, V>& value) { Mapping(value); }
    template<class K, class V> void Value(std::unordered_map<K, V>& value) { Mapping(value); }
    template<class T>
    void Mapping(T& value) {
        const auto size = Array(value.size());
        if (loading_) {
            value.clear();
            for (std::size_t i = 0; i < size; ++i) {
                auto entry = Element(i);
                entry.ObjectValue();
                typename T::key_type key{};
                entry.Field("key", key);
                auto [it, ok] = value.try_emplace(std::move(key));
                Require(ok, "duplicate key");
                entry.Field("value", it->second);
            }
        } else {
            std::size_t i = 0;
            for (auto& [k, item] : value) {
                auto entry = Element(i++);
                entry.ObjectValue();
                auto key = k;
                entry.Field("key", key);
                entry.Field("value", item);
            }
        }
    }

    template<class T> requires requires(T& value, Archive& ar) { value.Checkpoint(ar); }
    void Value(T& value) {
        ObjectValue();
        value.Checkpoint(*this);
    }
};

}  // namespace te::checkpoint

#pragma once

#include "chronostore/types.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace chronostore::detail {

/// In-memory inverted index mapping metric names and `key=value` tag pairs to sorted SeriesIds.
class TagIndex {
public:
    void IndexSeries(SeriesId sid, std::string_view metric, const TagSet& tags) {
        if (!indexed_ids_.insert(sid).second) {
            return;
        }
        InsertSorted(metric_postings_[std::string(metric)], sid);
        for (const auto& [k, v] : tags) {
            InsertSorted(tag_postings_[MakeTagKey(k, v)], sid);
        }
    }

    [[nodiscard]] std::vector<SeriesId> Match(std::string_view metric,
                                              const TagSet& tag_filter) const {
        auto m_it = metric_postings_.find(std::string(metric));
        if (m_it == metric_postings_.end()) {
            return {};
        }
        std::vector<SeriesId> result = m_it->second;
        for (const auto& [k, v] : tag_filter) {
            auto t_it = tag_postings_.find(MakeTagKey(k, v));
            if (t_it == tag_postings_.end()) {
                return {};
            }
            std::vector<SeriesId> intersected;
            intersected.reserve((std::min)(result.size(), t_it->second.size()));
            std::set_intersection(result.begin(), result.end(),
                                  t_it->second.begin(), t_it->second.end(),
                                  std::back_inserter(intersected));
            result = std::move(intersected);
            if (result.empty()) {
                return {};
            }
        }
        return result;
    }

    void Clear() noexcept {
        indexed_ids_.clear();
        metric_postings_.clear();
        tag_postings_.clear();
    }

    [[nodiscard]] size_t SeriesCount() const noexcept { return indexed_ids_.size(); }

private:
    static std::string MakeTagKey(std::string_view k, std::string_view v) {
        std::string out;
        out.reserve(k.size() + v.size() + 2);
        AppendEscaped(out, k);
        out.push_back('=');
        AppendEscaped(out, v);
        return out;
    }

    static void InsertSorted(std::vector<SeriesId>& vec, SeriesId sid) {
        auto it = std::lower_bound(vec.begin(), vec.end(), sid);
        if (it == vec.end() || *it != sid) {
            vec.insert(it, sid);
        }
    }

    std::unordered_set<SeriesId> indexed_ids_;
    std::unordered_map<std::string, std::vector<SeriesId>> metric_postings_;
    std::unordered_map<std::string, std::vector<SeriesId>> tag_postings_;
};

} // namespace chronostore::detail

#include "daemon/frame_sets.h"

#include <algorithm>
#include <cstdlib>

namespace fht {

FrameKind ExposureClassifier::classify(int camera, int64_t ts, float mean) {
    State& c = cams_[camera];
    FrameKind k = FrameKind::Unknown;
    if (c.seen) {
        // Rhythm: even gaps (fast camera mode) vs the pairs' short / long gaps.
        int64_t gap = ts - c.last_ts;
        bool even = gap > 0 && gap < kEvenMaxGapNs && c.prev_gap > 0 && std::llabs(gap - c.prev_gap) <= kEvenNs;
        c.even_run = even ? c.even_run + 1 : 0;
        c.uneven_run = even ? 0 : c.uneven_run + 1;
        c.prev_gap = gap > 0 && gap < kEvenMaxGapNs ? gap : 0;
        float hi = std::max(mean, c.last_mean), lo = std::min(mean, c.last_mean);
        bool contrast = hi >= kContrast * lo && hi - lo >= kMinStep;
        // Steady ends at the first contrast call (dark frames are back) or when the rhythm stays uneven (pairs in a
        // dark room); a dropped frame here and there (one or two uneven gaps) doesn't end it.
        if (contrast) c.even_run = 0, c.steady = false;
        else if (c.even_run >= kSteadyRun) c.steady = true;
        else if (c.uneven_run >= kUnsteadyRun) c.steady = false;
        if (c.steady) {
            k = FrameKind::Scene;
        } else if (contrast) {
            // Clear call against the previous frame, which was then the other kind: note its level too.
            k = mean > c.last_mean ? FrameKind::Scene : FrameKind::Dark;
            float& other = k == FrameKind::Scene ? c.dark_level : c.scene_level;
            other = other < 0 ? c.last_mean : other + 0.2f * (c.last_mean - other);
            c.clear_ts = ts;
        } else if (c.scene_level >= 0 && c.dark_level >= 0 && std::llabs(ts - c.clear_ts) < kLevelsNs) {
            k = mean > 0.5f * (c.scene_level + c.dark_level) ? FrameKind::Scene : FrameKind::Dark;
        } else if (ts > c.last_ts) {
            k = ts - c.last_ts >= kSceneGapNs ? FrameKind::Scene : FrameKind::Dark;
        }
        if (k != FrameKind::Unknown) {
            float& level = k == FrameKind::Scene ? c.scene_level : c.dark_level;
            level = level < 0 ? mean : level + 0.2f * (mean - level);
        }
        // Diagnostics: which place in the pair the scene frames hold (one interval only; a longer gap spans a
        // dropped frame and says nothing).
        if (k == FrameKind::Scene && !c.steady && ts > c.last_ts) {
            int64_t gap = ts - c.last_ts;
            int slot = gap < kSceneGapNs ? 1 : gap < 28'000'000 ? 0 : -1;
            if (slot >= 0) {
                if (c.slot >= 0 && slot != c.slot) ++swaps_;
                c.slot = slot;
            }
        }
    }
    c.seen = true;
    c.last_ts = ts;
    c.last_mean = mean;
    return k;
}

void FrameSetBuilder::add(const SetMember& m, const std::function<void(const FrameSet&)>& out) {
    // Join an open set taken at the same moment that doesn't have this camera yet.
    FrameSet* target = nullptr;
    for (auto& s : open_) {
        if (std::llabs(s.timestamp_ns - m.timestamp_ns) > kSameMomentNs) continue;
        bool has = std::any_of(s.members.begin(), s.members.end(), [&](const SetMember& x) { return x.camera == m.camera; });
        if (!has) { target = &s; break; }
    }
    if (!target) {
        open_.push_back(FrameSet{m.timestamp_ns, {}});
        target = &open_.back();
    }
    target->members.push_back(m);
    target->timestamp_ns = std::min(target->timestamp_ns, m.timestamp_ns);

    // Emit finished sets, oldest first.
    std::sort(open_.begin(), open_.end(), [](const FrameSet& a, const FrameSet& b) { return a.timestamp_ns < b.timestamp_ns; });
    for (auto it = open_.begin(); it != open_.end();) {
        bool full = static_cast<int>(it->members.size()) >= expected_;
        bool stale = m.timestamp_ns - it->timestamp_ns > kMaxWaitNs;
        if (full || stale) {
            (full ? full_ : partial_)++;
            out(*it);
            it = open_.erase(it);
        } else {
            ++it;
        }
    }
}

}  // namespace fht

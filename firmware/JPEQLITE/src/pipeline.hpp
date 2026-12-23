#pragma once
// pipeline.hpp -- integration glue (portable C++17, no Arduino).
//
// Wires the stage modules into one data path:
//
//   satellite frame ($DCR1 / $QZQSM)
//     -> dcr::ExactDedup        (retransmission suppression, receiver rules)
//     -> CrossArbiter           (canonical subject+facet identity,
//                                cross_key.h: first arrival wins,
//                                upgrades/downgrades/cancels emit)
//     -> dcr::Arbiter           (legacy satellite-form keys, dc=0:
//                                first-arrival policy, see below)
//     -> spec_from_dcr          (decoded fields -> rendering Spec)
//     -> core Renderer          (dictionary + fixed templates only)
//     -> guard_english_text     (final Japanese guard; never blocks)
//     -> split_for_transport    (200-byte chunks, [[TEST]] kept)
//     -> net PrioritySendQueue  (Python priority assignment)
//
// Network-side English rendering lives in net/ (net_render.h):
// offer_network_message() takes a rendered NetMessage (per-line
// priorities, content/subject keys, update flag) through the same
// arbiter + guard + split + queue path; offer_network_eew() is the
// render+offer entry point for the EEW latency path.  The older
// offer_network_text()/offer_network_report() remain for callers
// with pre-rendered text.
//
// Threading: this class is not internally locked.  The sketch confines
// each entry point to one task (EEW task for satellite EEW/J-ALERT,
// router task for the rest) and guards the shared queue with a mutex;
// the queue push itself is short and never blocks on I/O.

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <map>
#include <vector>
#include <algorithm>

#if __has_include("dcr_link.hpp")
#include "dcr_link.hpp"         // host build (-I spresense-link/include)
#else
#include "vendor/dcr_link.hpp"  // Arduino sketch layout (sync_modules.sh)
#endif
#if __has_include("jpeq_lite/render.hpp")
#include "jpeq_lite/render.hpp"
#else
#include "vendor/jpeq_lite/render.hpp"
#endif
#if __has_include("jpeq_lite/send_queue.h")
#include "jpeq_lite/send_queue.h"
#else
#include "vendor/jpeq_lite/send_queue.h"
#endif
#if __has_include("jpeq_lite/net_render.h")
#include "jpeq_lite/net_render.h"
#else
#include "vendor/jpeq_lite/net_render.h"
#endif
#if __has_include("jpeq_lite/cross_key.h")
#include "jpeq_lite/cross_key.h"
#else
#include "vendor/jpeq_lite/cross_key.h"
#endif
#include "spec_from_dcr.hpp"
#include "config/runtime_config.hpp"

namespace jpeq_lite_integration {

enum class OfferResult {
  kQueued,              // at least one chunk entered the send queue
  kSuppressedExactDup,  // satellite retransmission within its window
  kSuppressedArbiter,   // other source arrived first with same content
  kHeartbeat,           // link-health heartbeat consumed
  kEmpty,               // MT44 empty/null message, counted only
  kUnknownCategory,     // Dc7/Dc13/future: caller logs the raw frame
  kBadFrame,            // decode failed
  kNothingQueued,       // rendered/queued produced no chunk (oversize etc.)
  kDisabled,            // category disabled in runtime config
  kBelowThreshold,      // intensity below the send threshold
  kBuffered,            // marine: held for 120 s kind aggregation
};

struct PipelineCounters {
  uint64_t satellite_frames = 0;
  uint64_t exact_duplicates = 0;
  uint64_t arbiter_suppressed = 0;
  uint64_t unknown_categories = 0;
  uint64_t empty_mt44 = 0;
  uint64_t queued_chunks = 0;
  uint64_t guard_replacements = 0;  // lines the final guard had to change
  uint64_t disabled_categories = 0;  // satellite frames gated by config
  uint64_t below_threshold = 0;      // satellite EEW/EQ under threshold
};

class Pipeline {
 public:
  // dict may be nullptr (degraded rendering, visible code markers).
  // dict = dcr dictionary (satellite rendering); jpeq_dict = jpeq
  // dictionary (network rendering).  Either may be nullptr
  // (degraded rendering, visible markers).
  explicit Pipeline(const jpeq_lite::Dictionary* dict,
                    const jpeq_lite::Dictionary* jpeq_dict = nullptr)
      : renderer_(dict), net_renderer_(jpeq_dict), queue_(2200, 1024) {}
  // Queue cap = Python MAX_SEND_QUEUE_SIZE 2200. Entries/texts are
  // PSRAM-backed on device (>=64 B allocations); see send_queue.h.

  const jpeq_lite::NetRenderer& net_renderer() const {
    return net_renderer_;
  }
  const jpeq_lite::Renderer& renderer() const { return renderer_; }

  // Runtime config: satellite category gates (same ENABLE_* flags
  // as the network paths) and the duplicate-suppression window.
  // Defaults are all-enabled / 15 s, i.e. previous behaviour.
  void set_runtime_config(
      const jpeq_lite::runtime_config::RuntimeConfig& cfg) {
    cfg_ = cfg;
  }
  bool satellite_category_enabled(int mt, int dc, int provider,
                                  int country = 111) const {
    if (mt == 44) {
      // J-ALERT is Japan (A2=111) providers 2/3 only; a foreign
      // MT44 with provider 2/3 is not J-ALERT and must not be
      // gated by ENABLE_JALERT (2026-12-22 audit).  Other MT44
      // (L-ALERT etc.) has no Python flag.
      if (country == 111 && (provider == 2 || provider == 3))
        return cfg_.enable_jalert;
      return true;
    }
    switch (dc) {
      case 1: return cfg_.enable_eew;
      case 2: case 3: return cfg_.enable_eq;
      case 4: return cfg_.enable_megaquake;
      case 5: case 6: return cfg_.enable_tsunami;
      case 8: case 9: return cfg_.enable_volcano;
      case 10: return cfg_.enable_warning;
      case 11: return cfg_.enable_river_flood;
      case 12: return cfg_.enable_typhoon_info;
      default: return true;  // Dc14 marine etc.: no Python flag
    }
  }

  // Priority assignment for satellite categories, aligned with the
  // Python queue values (net/inputs-spec-v0.1.md section 9):
  // J-ALERT 0, urgent (EEW/EQ/tsunami) 1, weather/river 2, typhoon 3,
  // other 4.  The weather header/body anomaly (5 / 11-13) belongs to
  // the network weather path and is kept there until YNGMT decides;
  // satellite Dc10 lines travel together at priority 2.
  // Intensity threshold gate (2026-12-17, YNGMT): normal
  // earthquake reports from intensity 1 (MIN_SENDO_SCALE=10),
  // EEW from predicted maximum intensity 3 (EEW_MIN_SCALE=30).
  // Dc1 carries the predicted upper intensity code ul
  // (2=1, 3=2, 4=3, ..., 10=7; 11="or greater" suffix on ll,
  // 14=none, 15=unknown).  Unknown/none fail open: an EEW whose
  // intensity cannot be read is still broadcast.  Cancellations
  // always pass.  Dc2 (hypocenter) carries no intensity and Dc3
  // es=1 is "<4" (already >= 1 for an intensity report), so
  // normal reports pass at the intensity-1 threshold.
  bool satellite_intensity_ok(const dcr::Mt43& m) const {
    if (m.dc == 1) {
      if (m.it == 2) return true;  // cancellation
      int code = (m.ul == 11) ? m.ll : m.ul;
      static const int kScale[] = {0, 0, 10, 20, 30, 40,
                                   45, 50, 55, 60, 70};
      if (code < 1 || code > 10) return true;  // none/unknown
      return kScale[code] >= cfg_.eew_min_scale;
    }
    if (m.dc == 14) {
      // Marine is separate from weather level (2026-12-17,
      // YNGMT final): default sends everything, Lv.1 wind and
      // level-less fog/icing/swell included.  TFT may raise
      // MARINE_MIN_LEVEL; a downgrade/lift after a sent warning
      // is still sent once so subscribers see it end.
      if (!cfg_.enable_marine) return false;
      for (const auto& site : m.sites) {
        if (site.pl == 0) continue;
        int level = (site.a >= 20 && site.a <= 23) ? site.a - 19 : 0;
        if (level == 0) {
          if (site.a != 0) return true;  // fog/icing/swell/other
          // Lifted: send when all-send default, or this region
          // had a sent warning to close.
          if (cfg_.marine_min_level <= 1) return true;
          if (marine_level_.count(site.pl)) return true;
          continue;
        }
        if (level >= cfg_.marine_min_level) return true;
        auto it = marine_level_.find(site.pl);
        if (it != marine_level_.end() &&
            it->second >= cfg_.marine_min_level)
          return true;  // downgrade below threshold: notify once
      }
      return m.sites.empty();
    }
    if (m.dc == 10) {
      // Satellite weather follows WEATHER_MIN_LEVEL (default
      // Lv.3): special Lv.5, record-rain/landslide Lv.4,
      // tornado Lv.3, other/unknown fail open, lifted always.
      if (m.ar == 2) return true;
      for (const auto& site : m.sites) {
        if (site.pl == 0) continue;
        int level = (site.a >= 1 && site.a <= 7) ? 5
                    : (site.a == 21 || site.a == 23) ? 4
                    : (site.a == 22) ? 3 : 0;
        if (level == 0 || level >= cfg_.weather_min_level)
          return true;
      }
      return m.sites.empty();
    }
    if (m.dc == 3) {
      // es: 1=<4, 2=4, 3=5-, ... 7=7.  Map es=1 to intensity 1
      // (the report exists, so some site reached >= 1).
      int best = 0;
      for (const auto& site : m.sites)
        if (site.pl != 0 && site.a > best) best = site.a;
      static const int kScale[] = {0, 10, 40, 45, 50, 55, 60, 70};
      if (best < 1 || best > 7) return true;  // no site: fail open
      return kScale[best] >= cfg_.min_sendo_scale;
    }
    return true;  // Dc2 and all other categories
  }

  static int satellite_priority(int mt, int dc, int provider,
                                int country = 111) {
    using namespace jpeq_lite::priority;
    if (mt == 44)
      // Japan (A2=111) provider 1 (FMMC) and 4 are L-ALERT,
      // 2 and 3 are J-ALERT (spec_from_dcr kind assignment).
      // Provider 1 was missing here, so real L-ALERT went out
      // at normal priority 7 with no interrupt (2026-12-18
      // Ehime test telegrams, prio=7 in the send log).  A
      // foreign MT44 (A2 != 111) with provider 1-4 is another
      // country's alert, not J/L-ALERT: normal priority, no
      // interrupt (2026-12-22 audit).
      return (country == 111 &&
              (provider == 1 || provider == 2 || provider == 3 ||
               provider == 4))
                 ? kJalert
                 : kNormalOther;
    switch (dc) {
      case 1: return kEew;
      case 5: case 6: return kTsunami;
      case 2: case 3: case 4: return kNormalEq;
      case 10: case 14: return kNormalWeather;
      case 8: case 9: case 11: case 12: return kNormalTyphoon;
      default: return kNormalOther;
    }
  }
  static jpeq_lite::SendKind kind_for_priority(int priority) {
    if (priority == jpeq_lite::priority::kJalert)
      return jpeq_lite::SendKind::kJalert;
    if (priority <= jpeq_lite::priority::kUrgent)
      return jpeq_lite::SendKind::kUrgent;
    return jpeq_lite::SendKind::kNormal;
  }

  // Lines queued by the most recent offer (broadcast form, before
  // chunk split); the sketch records tsunami broadcasts into DM
  // history from these, as Python records at broadcast time.
  const std::vector<std::string>& last_lines() const {
    return last_lines_;
  }
  // Satellite lines from the most recent offer that contain a
  // dictionary-unknown word or a missing-field placeholder
  // (2026-12-17, YNGMT).  Test stage: they DO flow to
  // Meshtastic as-is; the sketch records them and mails a
  // correction request.  Revisit withholding once operation is
  // proven.  The network (ported JPEQ) path is not filtered.
  const std::vector<std::string>& last_unknown_lines() const {
    return last_unknown_lines_;
  }
  static bool satellite_unknown_line(const std::string& line) {
    static const char* kMarkers[] = {
        "(code ", "(untranslated)", "Unknown municipality name",
        " missing)"};
    for (const char* m : kMarkers)
      if (line.find(m) != std::string::npos) return true;
    // Unknown words now flow in Japanese (2026-12-20); record
    // them for dictionary registration.  The fixed-frame
    // "Japanese original" preservation is intentional, not unknown.
    if (line.find("Japanese original") == std::string::npos &&
        jpeq_lite::contains_japanese(line))
      return true;
    return false;
  }
  // Id of the most recent telegram offered (per-telegram trace).
  uint32_t last_tg_id() const { return last_tg_id_; }
  // MT44 test-judgement reason of the most recent MT44 offer
  // ("A1=0" / "A4-test" / "A11-test" / combinations, "" when
  // not a test or no MT44 yet); the sketch logs it so every
  // [[TEST]] prefix is explainable (2026-12-22 audit).
  const std::string& last_mt44_test_reason() const {
    return last_mt44_test_reason_;
  }
  // True when the most recent offer queued nothing because the
  // send queue's recent-duplicate window suppressed every
  // chunk (i.e. the same text went out moments ago); state
  // recorded for such an offer stands, unlike a queue drop.
  bool last_offer_dup_suppressed() const {
    return last_push_dup_suppressed_;
  }

  OfferResult offer_satellite_frame(const dcr::Frame& frame,
                                    int64_t nowEpochSec) {
    last_lines_.clear();
    last_unknown_lines_.clear();
    TgScope tg(*this);
    if (frame.kind == dcr::FrameKind::kHeartbeat) {
      link_health_.onHeartbeat(frame, nowEpochSec);
      return OfferResult::kHeartbeat;
    }
    ++counters_.satellite_frames;
    link_health_.onFrame(nowEpochSec);
    if (!cfg_.enable_satellite) {
      ++counters_.disabled_categories;
      return OfferResult::kDisabled;
    }
    if (frame.mt == 43) {
      dcr::Mt43 m;
      if (!dcr::decodeMt43(frame.raw, m)) {
        ++counters_.unknown_categories;
        return OfferResult::kUnknownCategory;
      }
      if (!satellite_category_enabled(43, m.dc, 0)) {
        ++counters_.disabled_categories;
        return OfferResult::kDisabled;
      }
      // Threshold gate before dedup/arbitration: a filtered
      // satellite EEW must not record state that suppresses a
      // later network report of the same event.
      if (!satellite_intensity_ok(m)) {
        ++counters_.below_threshold;
        return OfferResult::kBelowThreshold;
      }
      // Exact dedup is subject-aware: a level/scale change evicts the
      // subject's older entries so a downgrade back to a previous
      // level emits instead of looking like a retransmission.
      if (!exact_dedup_.firstSighting(frame, nowEpochSec,
                                      dcr::subjectKey(m))) {
        ++counters_.exact_duplicates;
        return OfferResult::kSuppressedExactDup;
      }
      bool is_update = (m.it == 1 || m.it == 2);
      auto specs = specs_from_mt43(m, nowEpochSec);
      if (specs.empty()) {
        ++counters_.unknown_categories;
        return OfferResult::kUnknownCategory;
      }
      // Cross-path arbitration on the canonical identity.  Dc5/Dc11
      // specs are one per non-padding site, in site order, matching
      // the identity facets one-to-one; only specs whose facet is
      // new/changed render, so a partial overlap with an earlier
      // network report sends just the uncovered regions/rivers.
      jpeq_lite::CrossIdentity identity =
          jpeq_lite::satelliteIdentity(sat_fields(m));
      jpeq_lite::CrossDecision cross;
      bool cross_ok = true;
      if (!identity.empty()) {
        cross = cross_arbiter_.offer(jpeq_lite::CrossSource::kSatellite,
                                     identity, is_update, nowEpochSec);
        cross_ok = cross.emit;
      }
      // Legacy satellite-form keys, for callers still supplying
      // them network-side.  dc=0 selects the first-arrival policy:
      // YNGMT's 2026-12-13 order (whichever path arrives first is
      // adopted; the later copy is not sent) supersedes the
      // satellite-primary categories in this pipeline.  The
      // dcr::Arbiter library semantics are unchanged.
      auto decision = arbiter_.offer(dcr::Source::kSatellite, 0,
                                     dcr::subjectKey(m), dcr::contentKey(m),
                                     is_update, nowEpochSec);
      if (!cross_ok ||
          decision == dcr::Decision::kSuppressDuplicate) {
        ++counters_.arbiter_suppressed;
        return OfferResult::kSuppressedArbiter;
      }
      if ((m.dc == 5 || m.dc == 10 || m.dc == 11) &&
          cross.facet_new.size() == specs.size()) {
        std::vector<jpeq_lite::Spec> kept;
        for (std::size_t i = 0; i < specs.size(); ++i)
          if (cross.facet_new[i]) kept.push_back(specs[i]);
        specs = std::move(kept);
        if (specs.empty()) {
          ++counters_.arbiter_suppressed;
          return OfferResult::kSuppressedArbiter;
        }
      }
      if (m.dc == 14) {
        // Per-region unchanged suppression (restored state makes
        // this hold across reboot): same warning code for the
        // region is DUP; a change or a lift of a known warning
        // sends.  A lift with no known prior warning is not
        // sent (subscribers never saw the warning).
        std::vector<jpeq_lite::Spec> kept;
        for (auto& spec : specs) {
          if (!spec.region || !spec.warning) { kept.push_back(spec); continue; }
          auto it = marine_code_.find(*spec.region);
          int code = static_cast<int>(*spec.warning);
          // A region already in the 120 s aggregation buffer
          // counts at its buffered (latest) code, so a repeat
          // of the buffered content is DUP and a change
          // replaces the buffered entry (2026-12-24).
          auto pend = marine_pending_code_.find(*spec.region);
          if (pend != marine_pending_code_.end()) {
            if (pend->second == code) continue;
          } else {
            if (it != marine_code_.end() && it->second == code)
              continue;
            if (code == 0 && it == marine_code_.end()) continue;
          }
          kept.push_back(spec);
        }
        specs = std::move(kept);
        if (specs.empty()) {
          ++counters_.arbiter_suppressed;
          return OfferResult::kSuppressedArbiter;
        }
      }
      int prio = satellite_priority(43, m.dc, 0);
      int queued = 0;
      // Marine/weather remembered levels are updated inside the
      // renderers before queueing; snapshot them so a queue
      // drop can roll the whole offer back (below).
      auto marine_code_snap = marine_code_;
      auto marine_level_snap = marine_level_;
      auto weather_level_snap = weather_level_;
      last_push_dup_suppressed_ = false;
      if (m.dc == 14) {
        // Marine only (2026-12-24, YNGMT): one announcement
        // arrives as several frames ~20 s apart, and grouping
        // per frame split the same kind (Icing, Dense fog)
        // across lines.  Hold the announcement for a fixed
        // 120 s from its first changed frame, aggregate areas
        // by kind across frames, then send once.  No other
        // category is delayed.  marine_code_/marine_level_
        // are applied only at flush, so a reboot inside the
        // window loses the buffer but not the warning: the
        // repeated broadcast is offered again because the
        // persisted state never marked it sent.
        int buffered = buffer_marine(specs, prio, nowEpochSec);
        if (buffered > 0) {
          // Not sent yet: do not let exact/arbiter state mark
          // this frame sent.  If the device reboots inside
          // the window, the repeated broadcast must be
          // offered again (marine_code_ was not applied
          // either); while running, the pending-code check
          // above suppresses unchanged repeats.
          exact_dedup_.forget(frame);
          arbiter_.forget(dcr::subjectKey(m));
          if (!identity.empty())
            cross_arbiter_.forgetIdentity(identity);
          return OfferResult::kBuffered;
        }
        return OfferResult::kNothingQueued;
      } else {
        for (auto& spec : specs) {
          // EEW cancellation quotes the previous EEW summary when the
          // frame itself cannot carry it (same need as the Python path).
          if (m.dc == 1 && m.it == 2 && !spec.previous &&
              !last_eew_summary_.empty())
            spec.previous = last_eew_summary_;
          queued += render_and_queue(spec, prio, nowEpochSec);
          if (m.dc == 1 && m.it != 2) remember_eew_summary(spec);
        }
      }
      if (queued > 0) {
        ++state_version_;
        return OfferResult::kQueued;
      }
      if (!last_push_dup_suppressed_) {
        // Nothing entered the send queue (overflow/oversize):
        // the dedup/arbiter/marine/weather state recorded above
        // must not mark this report sent, or its repeat would
        // be suppressed and it would never go out
        // (2026-12-22 audit).  Roll the offer back.
        exact_dedup_.forget(frame);
        arbiter_.forget(dcr::subjectKey(m));
        if (!identity.empty()) cross_arbiter_.forgetIdentity(identity);
        marine_code_ = marine_code_snap;
        marine_level_ = marine_level_snap;
        weather_level_ = weather_level_snap;
      }
      return OfferResult::kNothingQueued;
    }
    if (frame.mt == 44) {
      dcr::Mt44 m;
      if (!dcr::decodeMt44(frame.raw, m)) return OfferResult::kBadFrame;
      if (m.empty || (m.a1 == 0 && m.a3 == 0 && m.a4 == 0)) {
        // No provider/hazard and not an alert/update/cancel:
        // content-free null DCX even if reserved/EM bits are
        // set.  The null form actually broadcast carries
        // A2=111 (Japan), so requiring A2==0 let it through as
        // [[TEST]] [[LOCAL GOVERNMENT INFO]] Vn=0, 9 lines,
        // on 2026-12-19 16:21 (raw C6B2E40DE0...: A1=0,
        // A2=111, A3=0, A4=0, Vn=0, all other fields zero).
        // A1!=0 with provider/hazard zero still fails open.
        ++counters_.empty_mt44;
        return OfferResult::kEmpty;
      }
      last_mt44_test_reason_ = m.test_reason;
      if (!satellite_category_enabled(44, 0, m.a3, m.a2)) {
        ++counters_.disabled_categories;
        return OfferResult::kDisabled;
      }
      // Subject (alert identity) vs content (every rendered
      // field): a severity/instruction/target/onset change is
      // a different content under the same subject and emits;
      // only an unchanged repeat is a duplicate
      // (2026-12-22 audit).
      const std::string subject = dcr::subjectKey(m);
      const std::string content = dcr::contentKey(m);
      if (!exact_dedup_.firstSighting(frame, nowEpochSec, subject)) {
        ++counters_.exact_duplicates;
        return OfferResult::kSuppressedExactDup;
      }
      bool is_update = (m.a1 == 2 || m.a1 == 3);
      // dc=0: satellitePrimary() is false for MT44; J-ALERT/L-ALERT
      // primacy is expressed by priority 1 and by retiring the Yahoo
      // scraping path, not by arbiter suppression of network copies
      // (there is no network copy in Lite).
      auto decision = arbiter_.offer(dcr::Source::kSatellite, 0,
                                     subject, content,
                                     is_update, nowEpochSec);
      if (decision == dcr::Decision::kSuppressDuplicate) {
        ++counters_.arbiter_suppressed;
        return OfferResult::kSuppressedArbiter;
      }
      auto spec = spec_from_mt44(m, nowEpochSec);
      int prio = satellite_priority(44, 0, m.a3, m.a2);
      last_push_dup_suppressed_ = false;
      int queued = render_and_queue(
          spec, prio, nowEpochSec,
          prio == jpeq_lite::priority::kJalert);
      if (queued > 0) {
        ++state_version_;
        return OfferResult::kQueued;
      }
      if (!last_push_dup_suppressed_) {
        // Queue drop rollback, as on the MT43 path.
        exact_dedup_.forget(frame);
        arbiter_.forget(subject);
      }
      return OfferResult::kNothingQueued;
    }
    ++counters_.unknown_categories;
    return OfferResult::kUnknownCategory;
  }

  // Rendered network report (net_render): first-arrival
  // arbitration on the canonical cross identity (msg.cross,
  // filled by the net_parse parsers / renderers) and on the
  // legacy satellite-form keys when a caller supplies them
  // (dc=0 first-arrival policy, as on the satellite path), then
  // per-line guard + split + queue at each line's Python
  // priority.  A message with no lines records no arbitration
  // state, so it cannot suppress a later real report.
  OfferResult offer_network_message(const jpeq_lite::NetMessage& msg,
                                    int64_t nowEpochSec) {
    last_lines_.clear();
    TgScope tg(*this);
    if (msg.lines.empty()) return OfferResult::kNothingQueued;
    bool cross_ok = true;
    if (!msg.cross.empty()) {
      auto cross = cross_arbiter_.offer(jpeq_lite::CrossSource::kNetwork,
                                        msg.cross, msg.is_update,
                                        nowEpochSec);
      cross_ok = cross.emit;
    }
    auto decision = arbiter_.offer(dcr::Source::kNetwork, 0,
                                   msg.subject_key, msg.content_key,
                                   msg.is_update, nowEpochSec);
    if (!cross_ok ||
        decision == dcr::Decision::kSuppressDuplicate) {
      ++counters_.arbiter_suppressed;
      return OfferResult::kSuppressedArbiter;
    }
    int queued = 0;
    last_push_dup_suppressed_ = false;
    // Source tag at end of first line (YNGMT 2026-12-14; form
    // " [JMA]" etc., no delimiter, corrected 2026-12-14 04:12),
    // guard/split so it counts in the 200-byte first chunk.
    std::vector<jpeq_lite::NetMessage::Line> tagged = msg.lines;
    if (!msg.source_tag.empty() && !tagged.empty())
      tagged[0].text += " [" + msg.source_tag + "]";
    // Discord combined post for EEW (dc1: body + map URL) and EQ
    // (dc2: all lines), Python lines 7548-7567 / 7538-7541.  The
    // combined text rides the first chunk; other chunks skip
    // Discord.  Other categories post per line.
    bool combine = (msg.dc == 1 || msg.dc == 2) && tagged.size() > 1;
    std::string combined;
    if (combine) {
      for (size_t i = 0; i < tagged.size(); ++i) {
        if (i) combined += "\n";
        combined += jpeq_lite::guard_english_text(tagged[i].text);
      }
    }
    for (size_t i = 0; i < tagged.size(); ++i) {
      QueueOptions opt;
      opt.interrupt = (msg.dc == 1);  // EEW only interrupts pacing
      opt.discord_text = (combine && i == 0) ? combined : "";
      opt.discord_skip = combine && i > 0;
      // URL-line dedup exemptions (PARITY-DETAILS 5.3): weather URL
      // is Discord-only; volcano/river URL exempt on both routes.
      const std::string& t = tagged[i].text;
      if (t.rfind("[WX] Warning Info URL", 0) == 0)
        opt.discord_skip_dedup = true;
      if (t.rfind("[VOLCANO] Info URL", 0) == 0 ||
          t.rfind("[WX] Flood Info URL", 0) == 0)
        opt.skip_dedup = true;
      queued += guard_split_queue({t}, tagged[i].priority,
                                  msg.is_test, nowEpochSec, opt);
    }
    if (queued > 0) {
      ++state_version_;
      return OfferResult::kQueued;
    }
    if (!last_push_dup_suppressed_) {
      // Queue drop rollback, as on the satellite paths.
      arbiter_.forget(msg.subject_key.empty() ? msg.content_key
                                              : msg.subject_key);
      if (!msg.cross.empty()) cross_arbiter_.forgetIdentity(msg.cross);
    }
    return OfferResult::kNothingQueued;
  }

  // Render+offer entry point for network EEW (latency path).
  // previous_summary quotes the prior report on cancellation, as
  // in Python handle_eew; the caller keeps it per eventId (see
  // NetRenderer::eewDetailSummary).
  OfferResult offer_network_eew(const jpeq_lite::EewEvent& ev,
                                const jpeq_lite::RenderOptions& opt,
                                int64_t nowEpochSec,
                                const std::string& previous_summary = "") {
    jpeq_lite::NetMessage msg =
        net_renderer_.renderEew(ev, opt, previous_summary);
    // A cancellation payload may lack the origin time/epicenter
    // the first report carried; remember eventId -> subject so
    // the cancellation still collides with the emitted report.
    if (!ev.eventId.empty() && !msg.cross.facets.empty()) {
      const std::string& subject = msg.cross.facets[0].subject;
      if (ev.isCancel && subject.rfind("eew|net|", 0) == 0) {
        for (const auto& known : eew_subjects_) {
          if (known.first == ev.eventId) {
            for (auto& facet : msg.cross.facets)
              facet.subject = known.second;
            break;
          }
        }
      } else if (!ev.isCancel && subject.rfind("eew|net|", 0) != 0) {
        bool replaced = false;
        for (auto& known : eew_subjects_) {
          if (known.first == ev.eventId) {
            known.second = subject;
            replaced = true;
            break;
          }
        }
        if (!replaced) {
          if (eew_subjects_.size() >= 32) eew_subjects_.erase(
              eew_subjects_.begin());
          eew_subjects_.emplace_back(ev.eventId, subject);
        }
      }
    }
    return offer_network_message(msg, nowEpochSec);
  }

  // Pre-rendered network text.
  // Guard + split + queue still apply, exactly as on the satellite path.
  int offer_network_text(const std::string& text, int priority,
                         int64_t nowEpochSec, bool is_test = false,
                         const std::string& source_tag = "") {
    std::string t = text;
    if (!source_tag.empty()) t += " [" + source_tag + "]";
    return guard_split_queue({t}, priority, is_test, nowEpochSec);
  }

  // Network copy of a report the satellite path can also carry.
  // First arrival wins (YNGMT 2026-12-13): the arbiter suppresses the
  // later copy of the same content key from either path; updates
  // (upgrade/downgrade/correction/cancellation) always emit.  The
  // caller supplies the same content key the satellite side computes
  // (dcr::contentKey form); an empty key never suppresses.
  OfferResult offer_network_report(int dc, const std::string& content_key,
                                   bool is_update, const std::string& text,
                                   int priority, int64_t nowEpochSec,
                                   bool is_test = false,
                                   const std::string& subject_key = "") {
    (void)dc;  // first-arrival policy for every category (see above)
    auto decision = arbiter_.offer(dcr::Source::kNetwork, 0, subject_key,
                                   content_key, is_update, nowEpochSec);
    if (decision == dcr::Decision::kSuppressDuplicate) {
      ++counters_.arbiter_suppressed;
      return OfferResult::kSuppressedArbiter;
    }
    int queued = guard_split_queue({text}, priority, is_test, nowEpochSec);
    return queued > 0 ? OfferResult::kQueued
                      : OfferResult::kNothingQueued;
  }

  // DM reply lines (rank 7, other/DM):
  // each line is its own DM, guard + 200-byte split as everywhere.
  // dm_key present = PKI-encrypt to the requester; absent = plain
  // channel-key DM addressed to the target (Python fallback).
  int offer_dm_lines(
      const std::vector<std::string>& lines, const std::string& target,
      const std::optional<std::array<uint8_t, 32>>& dm_key,
      int64_t nowEpochSec, int dm_resends = 0) {
    TgScope tg(*this);
    int queued = 0;
    for (const auto& line : lines) {
      std::string g = jpeq_lite::guard_english_text(line);
      if (g != line) ++counters_.guard_replacements;
      auto chunks = jpeq_lite::split_for_transport({g}, 200, false);
      uint32_t group = ++group_counter_;
      for (size_t ci = 0; ci < chunks.size(); ++ci) {
        auto& chunk = chunks[ci];
        jpeq_lite::SendItem item;
        item.priority = jpeq_lite::priority::kDm;
        item.kind = jpeq_lite::SendKind::kDm;
        item.text = chunk;
        item.target = target;
        item.dm_key = dm_key;
        item.dm_resends = dm_resends;
        item.group_id = group;
        item.chunk_index = static_cast<uint16_t>(ci);
        item.chunk_count = static_cast<uint16_t>(chunks.size());
        item.discord_skip = true;
        item.tg_id = active_tg_id_;
        item.queued_epoch_sec = nowEpochSec;
        // A resend (routing error / ACK timeout, Python v3.9) must
        // not be eaten by the recent-duplicate window that recorded
        // the original push 15 s ago; dedup only the first attempt.
        auto r = queue_.push(
            item, static_cast<double>(nowEpochSec),
            dm_resends > 0 ? 0.0 : cfg_.duplicate_suppress_sec);
        if (r == jpeq_lite::PrioritySendQueue::PushResult::kQueued) {
          ++queued;
          ++counters_.queued_chunks;
        }
      }
    }
    return queued;
  }

  // Memorial batch (rank 8, scheduled/memorial; memorial
  // split mode) and other pre-rendered batches.  Discord copy per
  // item as Python _check_memorial does (route decides in sketch).
  int offer_memorial_batch(const std::vector<std::string>& texts,
                           int64_t nowEpochSec) {
    int queued = 0;
    for (const auto& text : texts) {
      QueueOptions opt;
      opt.kind = jpeq_lite::SendKind::kMemorial;
      opt.memorial_split = true;
      queued += guard_split_queue({text},
                                  jpeq_lite::priority::kMemorial, false,
                                  nowEpochSec, opt);
    }
    return queued;
  }

  // Maintenance relay (#msg DM, 2026-12-17): one [[JPEQ]] line,
  // broadcast like other telegrams (LoRa/MQTT/Discord via the
  // normal queue), 200-byte chunking per line.
  int offer_maintenance(const std::vector<std::string>& lines,
                        int64_t nowEpochSec) {
    TgScope tg(*this);
    return guard_split_queue(lines, jpeq_lite::priority::kNormalOther,
                             false, nowEpochSec);
  }

  std::optional<jpeq_lite::SendItem> pop() { return queue_.pop(); }
  std::size_t queue_size() const { return queue_.size(); }
  std::size_t queue_capacity() const { return queue_.capacity(); }
  std::size_t queue_dropped() const {
    return queue_.droppedOverflowCount();
  }
  std::size_t queue_urgent_overflow() const {
    return queue_.urgentOverflowCount();
  }
  std::size_t queue_high_water() const { return queue_.highWater(); }
  std::size_t queue_text_bytes() const {
    return queue_.queuedTextBytes();
  }
  void clear_queue() { queue_.clear(); }

  // testall serial command (2026-12-14): queue one rendered
  // pattern (src/test_all.hpp) as [[TEST]]-prefixed LoRa chunks.
  // Lines already carrying [[TEST]] (Rc=7 / A1=0 forms, network
  // is_test rendering) keep it; the rest get it here, and
  // split_for_transport(is_test) prefixes continuation chunks.
  // The source tag goes at the end of the first line exactly as
  // on the live paths (empty tag = the [[SCH_TX]] status form,
  // unchanged).  All patterns queue at priority 95 (below every
  // real-traffic priority) with kind normal, so
  // normal pacing applies, pattern order is preserved (FIFO
  // within one priority), and any real traffic overtakes the
  // test instead of waiting behind ~56 example chunks; urgent
  // EEW/J-ALERT chunks preempt in the TX task, which also aborts
  // the run via remove_test_run().
  // Dedup is bypassed (a repeated testall run must transmit
  // again) and the chunks are LoRa-only (no MQTT/Discord copy,
  // like pacetest).  Returns the queued chunk count.
  int offer_test_pattern(const std::vector<std::string>& lines,
                         const std::string& source_tag,
                         uint32_t run, int pattern_index,
                         int64_t nowEpochSec) {
    std::vector<std::string> tagged;
    for (const auto& line : lines) {
      if (line.rfind("[[TEST]]", 0) == 0)
        tagged.push_back(line);
      else
        tagged.push_back("[[TEST]] " + line);
    }
    if (!source_tag.empty() && !tagged.empty())
      tagged[0] += " [" + source_tag + "]";
    QueueOptions opt;
    opt.discord_skip = true;
    opt.skip_dedup = true;
    opt.bypass_dedup = true;
    opt.test_run = run;
    opt.test_pattern = pattern_index;
    opt.lora_only = true;
    return guard_split_queue(tagged, 95, true, nowEpochSec, opt);
  }
  // Drop every still-queued chunk of a testall run (abort on
  // urgent traffic / `testall stop`).  Chunks already popped into
  // the TX task's held set are the sketch's to drop.  Returns the
  // number removed.
  int remove_test_run(uint32_t run) {
    return static_cast<int>(queue_.remove_if(
        [run](const jpeq_lite::SendItem& item) {
          return item.test_run == run;
        }));
  }
  // Serial qtest injection: n unique [[TEST]] chunks at `priority`,
  // bypassing dedup. Returns {queued, dropped-overflow}.
  std::pair<int, int> offer_test_chunks(int n, int priority,
                                        int64_t nowEpochSec) {
    int queued = 0, dropped = 0;
    for (int i = 0; i < n; ++i) {
      jpeq_lite::SendItem item;
      item.priority = priority;
      item.kind = kind_for_priority(priority);
      char buf[96];
      std::snprintf(buf, sizeof(buf),
                    "[[TEST]] qtest %lld-%d queue flood probe",
                    static_cast<long long>(nowEpochSec), i);
      item.text = buf;
      item.tg_id = ++tg_counter_;
      last_tg_id_ = item.tg_id;
      item.queued_epoch_sec = nowEpochSec;
      item.group_id = ++group_counter_;
      auto r = queue_.push(item, static_cast<double>(nowEpochSec), 0);
      if (r == jpeq_lite::PrioritySendQueue::PushResult::kQueued)
        ++queued;
      else if (r ==
               jpeq_lite::PrioritySendQueue::PushResult::kDroppedOverflow)
        ++dropped;
    }
    return {queued, dropped};
  }
  const PipelineCounters& counters() const { return counters_; }

  // ---- persistent sent-state (2026-12-17, YNGMT) ----
  // Marine warnings burst-resent on every reboot because all
  // dedup state was RAM-only.  The sketch snapshots this text
  // from housekeep (internal stack) whenever state_version()
  // changes and restores it at boot before tasks start, so an
  // unchanged marine/weather/flood/volcano/EQ state is DUP
  // after reboot while a level change or lift still sends.
  uint32_t state_version() const { return state_version_; }
  // Active marine warnings for the #MW DM reply: (broadcast
  // prefix, area) pairs, lifted (code 0) excluded.  Kind wording
  // mirrors core mt43_marine exactly.
  std::vector<std::pair<std::string, std::string>>
  marine_dm_entries() const {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& [region, code] : marine_code_) {
      if (code == 0) continue;
      std::string kind;
      switch (code) {
        case 10: kind = "Icing"; break;
        case 11: kind = "Dense fog"; break;
        case 12: kind = "Swell"; break;
        case 20: kind = "<Lv.1> Wind"; break;
        case 21: kind = "<Lv.2> Gale"; break;
        case 22: kind = "<Lv.3> Storm"; break;
        case 23: kind = "<Lv.4> Typhoon"; break;
        default:
          kind = renderer_.en("marine_warning_code", code);
          break;
      }
      out.push_back({"[MW] " + kind,
                     renderer_.en("marine_region", region)});
    }
    return out;
  }
  std::string serialize_state() const {
    std::string o = "JPEQLITE-STATE 1\n";
    o += exact_dedup_.serializeState();
    o += arbiter_.serializeState();
    o += cross_arbiter_.serializeState();
    char buf[96];
    for (const auto& [region, code] : marine_code_) {
      std::snprintf(buf, sizeof(buf), "M\t%lld\t%d\n",
                    (long long)region, code);
      o += buf;
    }
    for (const auto& [key, level] : weather_level_) {
      o += "W\t" + dcr::stateEscape(key);
      std::snprintf(buf, sizeof(buf), "\t%d\n", level);
      o += buf;
    }
    return o;
  }
  int restore_state(const std::string& text) {
    int n = 0; size_t b = 0;
    while (b < text.size()) {
      size_t e = text.find('\n', b);
      std::string line = text.substr(
          b, e == std::string::npos ? std::string::npos : e - b);
      b = e == std::string::npos ? text.size() : e + 1;
      if (line.empty() || line.rfind("JPEQLITE-STATE", 0) == 0)
        continue;
      auto f = dcr::stateSplit(line);
      if (f.empty()) continue;
      if (f[0] == "X") n += exact_dedup_.restoreStateLine(f);
      else if (f[0] == "A") n += arbiter_.restoreStateLine(f);
      else if (f[0] == "C") n += cross_arbiter_.restoreStateLine(f);
      else if (f[0] == "M" && f.size() == 3) {
        int64_t region = std::atoll(f[1].c_str());
        int code = std::atoi(f[2].c_str());
        marine_code_[region] = code;
        if (code >= 20 && code <= 23)
          marine_level_[region] = code - 19;
        ++n;
      } else if (f[0] == "W" && f.size() == 3) {
        weather_level_[dcr::stateUnescape(f[1])] =
            std::atoi(f[2].c_str());
        ++n;
      }
    }
    return n;
  }
  dcr::Health link_state(int64_t nowEpochSec) const {
    return link_health_.state(nowEpochSec);
  }
  bool network_only(int64_t nowEpochSec) const {
    return link_health_.networkOnly(nowEpochSec);
  }

 private:
  // One telegram id per offer call: nested guard_split_queue
  // calls (per line / per spec) share it; a bare guard call
  // (memorial line, test pattern, pre-rendered text) mints its
  // own.  last_tg_id_ lets the sketch log the queue stage.
  struct TgScope {
    explicit TgScope(Pipeline& p) : p_(p), prev_(p.active_tg_id_) {
      if (!p_.active_tg_id_) {
        p_.active_tg_id_ = ++p_.tg_counter_;
        p_.last_tg_id_ = p_.active_tg_id_;
      }
    }
    ~TgScope() { p_.active_tg_id_ = prev_; }
    Pipeline& p_;
    uint32_t prev_;
  };
  friend struct TgScope;

  static jpeq_lite::SatFields sat_fields(const dcr::Mt43& m) {
    jpeq_lite::SatFields f;
    f.dc = m.dc;
    f.it = m.it;
    f.at_month = m.atMo;
    f.at_day = m.atD;
    f.at_hour = m.atH;
    f.at_minute = m.atMi;
    f.ot_day = m.otD;
    f.ot_hour = m.otH;
    f.ot_minute = m.otM;
    f.ep = m.ep;
    f.ma = m.ma;
    f.ul = m.ul;
    f.dw = m.dw;
    f.td_day = m.tdD;
    f.td_hour = m.tdH;
    f.td_minute = m.tdM;
    f.vo = m.vo;
    f.tn = m.tn;
    f.dt = m.dt;
    f.du = m.du;
    f.ar = m.ar;
    f.bt_day = m.btD;
    f.bt_hour = m.btH;
    f.bt_minute = m.btM;
    for (const auto& site : m.sites) {
      if (site.pl == 0) continue;  // padding
      f.sites.push_back(jpeq_lite::SatFields::Site{site.a, site.pl});
    }
    return f;
  }

  // Marine aggregation (2026-12-24, YNGMT): hold one Dc14
  // announcement for a fixed 120 s from its first changed
  // frame and group areas by rendered kind prefix across all
  // frames of that announcement ("[MW] <Lv.3> Storm",
  // "[MW] Dense fog", "[MW] <U/G Lv.4> Typhoon",
  // "[MW] <LIFTED>"), areas joined with " | " after ": ",
  // split so each line stays <=200 bytes, title once first.
  // The window is fixed, not extended by later frames: the
  // announcement batch is ~20 s x a few frames, and a fixed
  // deadline bounds the delay at 120 s.  A frame with a
  // different announcement title flushes the held batch
  // first, so a newer announcement never merges into or
  // hides behind the older one.  A region changing again
  // inside the window replaces its buffered entry (latest
  // content wins); an unchanged repeat is filtered before
  // buffering by the pending-code check in the Dc14 branch.
  // State (marine_code_/marine_level_) is applied only when
  // the batch actually queues, so a reboot inside the window
  // re-offers the warning from the repeated broadcast
  // instead of suppressing it as already sent.  The buffer
  // holds a few short strings (areas of one announcement);
  // allocations >=64 B are PSRAM-backed on device, as with
  // the send queue, so internal heap is not regressed.
  struct MarinePendingGroup {
    std::string prefix;
    std::vector<std::pair<int64_t, std::string>> areas;  // region, area
  };
  struct MarinePending {
    bool active = false;
    std::string title;
    bool is_test = false;
    int priority = 5;
    int64_t deadline_sec = 0;
    std::vector<MarinePendingGroup> groups;
    std::vector<std::string> individual_lines;
  };
  MarinePending marine_pending_;
  std::map<int64_t, int> marine_pending_code_;

  int buffer_marine(std::vector<jpeq_lite::Spec>& specs,
                    int priority, int64_t nowEpochSec) {
    // Title of this frame decides the batch identity.
    std::string title;
    bool is_test = false;
    for (auto& spec : specs) {
      auto lines = renderer_.render(spec);
      if (lines.size() >= 2) {
        title = lines[0] + " [DCR]";
        is_test = jpeq_lite::Renderer::is_test(spec);
        break;
      }
    }
    if (marine_pending_.active &&
        (title != marine_pending_.title ||
         nowEpochSec >= marine_pending_.deadline_sec)) {
      // Different announcement, or the held batch is already
      // due: send the held batch before starting a new one.
      flush_marine(nowEpochSec, true);
    }
    if (!marine_pending_.active) {
      marine_pending_ = MarinePending{};
      marine_pending_.active = true;
      marine_pending_.title = title;
      marine_pending_.is_test = is_test;
      marine_pending_.priority = priority;
      marine_pending_.deadline_sec = nowEpochSec + 120;
    }
    int buffered = 0;
    for (auto& spec : specs) {
      auto lines = renderer_.render(spec);
      if (!spec.region || !spec.warning || lines.size() < 2) {
        for (auto& l : lines)
          marine_pending_.individual_lines.push_back(l);
        ++buffered;
        continue;
      }
      std::string content = lines[1];
      if (satellite_unknown_line(content))
        last_unknown_lines_.push_back(content);
      int code = static_cast<int>(*spec.warning);
      int level = (code >= 20 && code <= 23) ? code - 19 : 0;
      // U/G, D/G tag from the remembered (pre-batch) wind
      // level; grouping is by the tagged prefix, so upgrades
      // and plain reports never merge into one line.
      if (level > 0) {
        auto prev_level = marine_level_.find(*spec.region);
        if (prev_level != marine_level_.end() &&
            prev_level->second != level) {
          const char* tag = level > prev_level->second
                                ? "<U/G Lv."
                                : "<D/G Lv.";
          size_t pos = content.find("<Lv.");
          if (pos != std::string::npos)
            content.replace(pos, 4, tag);
        }
      }
      size_t sep = content.rfind(": ");
      std::string prefix = sep == std::string::npos
                               ? content
                               : content.substr(0, sep);
      std::string area = sep == std::string::npos
                             ? std::string()
                             : content.substr(sep + 2);
      // Latest content per region wins inside the window:
      // drop any earlier buffered entry for this region.
      for (auto& g : marine_pending_.groups) {
        auto& a = g.areas;
        a.erase(std::remove_if(a.begin(), a.end(),
                               [&](const auto& e) {
                                 return e.first == *spec.region;
                               }),
                a.end());
      }
      MarinePendingGroup* g = nullptr;
      for (auto& cand : marine_pending_.groups)
        if (cand.prefix == prefix) { g = &cand; break; }
      if (!g) {
        marine_pending_.groups.push_back({prefix, {}});
        g = &marine_pending_.groups.back();
      }
      bool dup_area = false;
      for (const auto& e : g->areas)
        if (e.second == area) dup_area = true;
      if (!area.empty() && !dup_area)
        g->areas.push_back({*spec.region, area});
      marine_pending_code_[*spec.region] = code;
      ++buffered;
    }
    return buffered;
  }

  // Send the held marine batch when due (or forced).  Called
  // once a second from the router task; marine priority is
  // unchanged, so EEW/J-ALERT still overtake it in the queue
  // and are never delayed by the aggregation wait.
  // Returns queued chunk count (0 = nothing due / kept for
  // retry after a queue drop, state not yet applied).
 public:
  int flush_marine(int64_t nowEpochSec, bool force = false) {
    if (!marine_pending_.active) return 0;
    if (!force && nowEpochSec < marine_pending_.deadline_sec)
      return 0;
    last_lines_.clear();
    std::vector<std::string> lines;
    // Same title within 15 min is the same announcement
    // batch (late frames after a flush); send the title once.
    bool repeat_title =
        marine_pending_.title == last_marine_title_ &&
        nowEpochSec >= last_marine_title_sec_ &&
        nowEpochSec - last_marine_title_sec_ <= 900;
    if (!repeat_title && !marine_pending_.title.empty())
      lines.push_back(marine_pending_.title);
    for (const auto& g : marine_pending_.groups) {
      if (g.areas.empty()) continue;
      std::string line = g.prefix + ": ";
      bool first_area = true;
      for (const auto& e : g.areas) {
        std::string add = first_area ? e.second : " | " + e.second;
        if (!first_area && line.size() + add.size() > 200) {
          lines.push_back(line);
          line = g.prefix + ": " + e.second;
        } else {
          line += add;
        }
        first_area = false;
      }
      lines.push_back(line);
    }
    for (const auto& l : marine_pending_.individual_lines)
      lines.push_back(l);
    if (lines.empty()) {
      marine_pending_ = MarinePending{};
      marine_pending_code_.clear();
      return 0;
    }
    TgScope tg(*this);
    last_push_dup_suppressed_ = false;
    int queued = guard_split_queue(lines, marine_pending_.priority,
                                   marine_pending_.is_test,
                                   nowEpochSec);
    if (queued == 0 && !last_push_dup_suppressed_) {
      // Queue drop: keep the batch and retry on a later tick
      // (deadline pushed out so the 1 s tick does not spin);
      // state stays unapplied, so nothing is marked sent.
      marine_pending_.deadline_sec = nowEpochSec + 30;
      return 0;
    }
    if (!repeat_title && !marine_pending_.title.empty()) {
      last_marine_title_ = marine_pending_.title;
      last_marine_title_sec_ = nowEpochSec;
    }
    for (const auto& [region, code] : marine_pending_code_) {
      if (code == 0) {
        marine_level_.erase(region);
        marine_code_.erase(region);
      } else {
        marine_code_[region] = code;
        if (code >= 20 && code <= 23)
          marine_level_[region] = code - 19;
        else
          marine_level_.erase(region);
      }
    }
    marine_pending_ = MarinePending{};
    marine_pending_code_.clear();
    ++state_version_;
    return queued;
  }
  bool marine_pending() const { return marine_pending_.active; }

 private:
  int render_and_queue(const jpeq_lite::Spec& spec, int priority,
                       int64_t nowEpochSec,
                       bool interrupt = false) {
    // Interrupt only EEW (Dc1) here; MT44 caller passes true
    // only for J-ALERT/L-ALERT.  Normal items order by rank.
    if (spec.dc && *spec.dc == 1) interrupt = true;
    auto lines = renderer_.render(spec);
    // Marine U/G, D/G, lifted (2026-12-17): compare with the
    // region's previous wind level; first sighting is plain
    // <Lv.n>, a change is <U/G Lv.n>/<D/G Lv.n>, and
    // warning code 0 renders <ALL LIFTED> and clears the state.
    if (spec.dc && *spec.dc == 14 && spec.warning && spec.region &&
        lines.size() > 1) {
      int level = (*spec.warning >= 20 && *spec.warning <= 23)
                      ? static_cast<int>(*spec.warning - 19)
                      : 0;
      auto it = marine_level_.find(*spec.region);
      if (level > 0) {
        if (it != marine_level_.end() && it->second != level) {
          const char* tag = level > it->second ? "<U/G Lv."
                                               : "<D/G Lv.";
          size_t pos = lines[1].find("<Lv.");
          if (pos != std::string::npos)
            lines[1].replace(pos, 4, tag);
        }
        marine_level_[*spec.region] = level;
        marine_code_[*spec.region] =
            static_cast<int>(*spec.warning);
      } else if (*spec.warning == 0) {
        marine_level_.erase(*spec.region);
        marine_code_.erase(*spec.region);
      } else {
        marine_code_[*spec.region] =
            static_cast<int>(*spec.warning);
      }
    }
    // Weather U/G, D/G, lifted (2026-12-17, YNGMT): compare
    // with the remembered level for this office + kind family,
    // whichever path set it last on the satellite side; a
    // change rewrites <Lv.n> to <U/G Lv.n>/<D/G Lv.n> and the
    // L: transition to L:old->new.  Returning to a previous
    // level emits again (cross facet changed), never suppressed
    // as a retransmission.  Lifted clears the memory so a
    // re-issue is a plain <Lv.n>.
    if (spec.dc && *spec.dc == 10 && spec.region && spec.subcategory &&
        lines.size() > 1) {
      std::string family =
          jpeq_lite::weatherFamilyFromSatWw(
              static_cast<int>(*spec.subcategory));
      if (!family.empty()) {
        std::string key = jpeq_lite::weatherSubject(*spec.region, family);
        auto it = weather_level_.find(key);
        bool lifted = spec.state && *spec.state == 2;
        if (lifted) {
          if (it != weather_level_.end()) {
            std::string from = "(L:" + std::to_string(it->second) + "->1";
            size_t pos = lines[1].find("(L:");
            size_t end = lines[1].find("->1", pos);
            if (pos != std::string::npos && end != std::string::npos)
              lines[1].replace(pos, end - pos + 3, from);
          }
          weather_level_.erase(key);
        } else if (spec.level) {
          int level = static_cast<int>(*spec.level);
          if (it != weather_level_.end() && it->second != level) {
            const char* tag =
                level > it->second ? "<U/G Lv." : "<D/G Lv.";
            size_t pos = lines[1].find("<Lv.");
            if (pos != std::string::npos)
              lines[1].replace(pos, 4, tag);
            // Rendered first/no-change form has no L:n inside
            // the parentheses; insert the transition after "(".
            // (If a future render carries "(L:..", replace it.)
            std::string trans = "(L:" + std::to_string(it->second) +
                                "->" + std::to_string(level) + " ";
            size_t lp = lines[1].find("(L:");
            if (lp != std::string::npos) {
              size_t le = lines[1].find(' ', lp);
              if (le != std::string::npos)
                lines[1].replace(lp, le - lp + 1, trans);
            } else {
              size_t paren = lines[1].find(" (");
              if (paren != std::string::npos)
                lines[1].replace(paren + 1, 1, trans);
            }
          }
          weather_level_[key] = level;
        }
      }
    }
    // Test stage (2026-12-17): unknown/missing lines flow as-is;
    // note them for history + correction mail (last_unknown_lines).
    for (const auto& l : lines)
      if (satellite_unknown_line(l)) last_unknown_lines_.push_back(l);
    if (!lines.empty()) lines[0] += " [DCR]";  // source tag 2026-12-14
    // Satellite EEW (dc=1) / EQ (dc=2): one combined Discord post
    // for all lines, as the network path does; per-line posts were
    // the group-C defect.  LoRa queueing is unchanged per line.
    if (spec.dc && (*spec.dc == 1 || *spec.dc == 2) &&
        lines.size() > 1) {
      std::string combined;
      for (size_t i = 0; i < lines.size(); ++i) {
        if (i) combined += "\n";
        combined += jpeq_lite::guard_english_text(lines[i]);
      }
      int queued = 0;
      for (size_t i = 0; i < lines.size(); ++i) {
        QueueOptions opt;
        opt.interrupt = interrupt;
        if (i == 0) opt.discord_text = combined;
        else opt.discord_skip = true;
        queued += guard_split_queue(
            {lines[i]}, priority, jpeq_lite::Renderer::is_test(spec),
            nowEpochSec, opt);
      }
      return queued;
    }
    QueueOptions opt;
    opt.interrupt = interrupt;
    return guard_split_queue(lines, priority,
                             jpeq_lite::Renderer::is_test(spec),
                             nowEpochSec, opt);
  }

  struct QueueOptions {
    std::string discord_text;
    bool discord_skip = false;
    bool skip_dedup = false;
    bool discord_skip_dedup = false;
    bool memorial_split = false;
    bool interrupt = false;  // EEW/J-ALERT/L-ALERT only
    std::optional<jpeq_lite::SendKind> kind;
    // testall only (see offer_test_pattern).
    bool bypass_dedup = false;
    uint32_t test_run = 0;
    int test_pattern = -1;
    bool lora_only = false;
  };

  // Each line is one Python queue item; its split chunks form a
  // group for pacing (5 s split gap, kind tail after the last).
  int guard_split_queue(const std::vector<std::string>& lines, int priority,
                        bool is_test, int64_t nowEpochSec) {
    return guard_split_queue(lines, priority, is_test, nowEpochSec,
                             QueueOptions{});
  }
  int guard_split_queue(const std::vector<std::string>& lines, int priority,
                        bool is_test, int64_t nowEpochSec,
                        const QueueOptions& opt) {
    int queued = 0;
    for (const auto& line : lines) {
      std::string g = jpeq_lite::guard_english_text(line);
      if (g != line) ++counters_.guard_replacements;
      last_lines_.push_back(g);
      std::vector<std::string> chunks;
      if (opt.memorial_split) {
        chunks = jpeq_lite::split_message(g, 200, true);
      } else {
        chunks = jpeq_lite::split_for_transport({g}, 200, is_test);
      }
      uint32_t group = ++group_counter_;
      for (size_t ci = 0; ci < chunks.size(); ++ci) {
        jpeq_lite::SendItem item;
        item.priority = priority;
        item.interrupt = opt.interrupt;
        item.kind = opt.kind ? *opt.kind
                    : opt.interrupt ? kind_for_priority(priority)
                                    : jpeq_lite::SendKind::kNormal;
        item.text = chunks[ci];
        item.group_id = group;
        item.chunk_index = static_cast<uint16_t>(ci);
        item.chunk_count = static_cast<uint16_t>(chunks.size());
        // Discord receives the unsplit line once (1950-char split
        // in its worker), never the LoRa chunks.
        item.discord_text =
            ci == 0 ? (opt.discord_text.empty() && chunks.size() > 1
                           ? g
                           : opt.discord_text)
                    : "";
        item.discord_skip = opt.discord_skip || ci > 0;
        item.skip_dedup = opt.skip_dedup;
        item.discord_skip_dedup = opt.discord_skip_dedup;
        item.test_run = opt.test_run;
        item.test_pattern = opt.test_pattern;
        item.lora_only = opt.lora_only;
        item.tg_id = active_tg_id_ ? active_tg_id_ : ++tg_counter_;
        if (!active_tg_id_) last_tg_id_ = item.tg_id;
        item.queued_epoch_sec = nowEpochSec;
        auto r = queue_.push(
            item, static_cast<double>(nowEpochSec),
            opt.bypass_dedup ? 0.0 : cfg_.duplicate_suppress_sec);
        if (r == jpeq_lite::PrioritySendQueue::PushResult::kQueued) {
          ++queued;
          ++counters_.queued_chunks;
        } else if (r == jpeq_lite::PrioritySendQueue::PushResult::
                            kSuppressedDuplicate) {
          last_push_dup_suppressed_ = true;
        }
      }
    }
    return queued;
  }

  void remember_eew_summary(const jpeq_lite::Spec& spec) {
    auto lines = renderer_.render(spec);
    if (lines.empty()) return;
    std::string first = lines[0];
    const std::string prefix = "[EEW] ";
    if (first.rfind(prefix, 0) == 0) first.erase(0, prefix.size());
    last_eew_summary_ = first;
  }

  jpeq_lite::runtime_config::RuntimeConfig cfg_;
  jpeq_lite::Renderer renderer_;
  jpeq_lite::NetRenderer net_renderer_;
  jpeq_lite::PrioritySendQueue queue_;
  dcr::ExactDedup exact_dedup_;
  dcr::Arbiter arbiter_;
  jpeq_lite::CrossArbiter cross_arbiter_;
  std::vector<std::pair<std::string, std::string>> eew_subjects_;
  std::vector<std::string> eew_processed_;  // eventId:serial / :cancel
  dcr::LinkHealth link_health_;
  PipelineCounters counters_;
  std::string last_eew_summary_;
  std::vector<std::string> last_lines_;
  std::vector<std::string> last_unknown_lines_;
  // Marine wind level per region, for <U/G Lv.n>/<D/G Lv.n>
  // (2026-12-17, YNGMT: follow JPEQ weather syntax, lifted too).
  std::map<int64_t, int> marine_level_;
  // Marine warning code per region (incl. fog/icing/swell),
  // persisted so unchanged warnings stay DUP across reboot.
  std::map<int64_t, int> marine_code_;
  std::string last_marine_title_;
  int64_t last_marine_title_sec_ = 0;
  uint32_t state_version_ = 0;
  // Weather level per wx|<office>|<family> subject (satellite
  // side), for <U/G Lv.n>/<D/G Lv.n>/<LIFTED> transitions.
  std::map<std::string, int> weather_level_;
  uint32_t group_counter_ = 0;
  uint32_t tg_counter_ = 0;
  std::string last_mt44_test_reason_;
  bool last_push_dup_suppressed_ = false;
  uint32_t active_tg_id_ = 0;
  uint32_t last_tg_id_ = 0;
};

}  // namespace jpeq_lite_integration

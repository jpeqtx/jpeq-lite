// dm_query.cpp -- see dm_query.h.  Every form mirrors the Python
// functions named there; keep them in lockstep.
#include "jpeq_lite/dm_query.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace jpeq_lite {
namespace {

std::string lowerOf(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower((unsigned char)c));
  return s;
}
std::string trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && std::isspace((unsigned char)s[b])) ++b;
  while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
  return s.substr(b, e - b);
}
std::vector<std::string> splitWs(const std::string& s) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && std::isspace((unsigned char)s[i])) ++i;
    size_t j = i;
    while (j < s.size() && !std::isspace((unsigned char)s[j])) ++j;
    if (j > i) out.push_back(s.substr(i, j - i));
    i = j;
  }
  return out;
}
std::string join(const std::vector<std::string>& v, const char* sep) {
  std::string out;
  for (size_t i = 0; i < v.size(); ++i) {
    if (i) out += sep;
    out += v[i];
  }
  return out;
}
bool allDigits(const std::string& s) {
  if (s.empty()) return false;
  for (char c : s) if (!std::isdigit((unsigned char)c)) return false;
  return true;
}
// Python _dm_parse_count: empty -> 5, <=0 invalid, cap 10.
std::optional<int> parseCount(const std::string& digits) {
  if (digits.empty()) return 5;
  long n = std::strtol(digits.c_str(), nullptr, 10);
  if (n <= 0) return std::nullopt;
  return static_cast<int>(std::min<long>(n, 10));
}
int scaleForLabel(const std::string& label) {
  if (label == "1") return 10;
  if (label == "2") return 20;
  if (label == "3") return 30;
  if (label == "4") return 40;
  if (label == "5-") return 45;
  if (label == "5+") return 50;
  if (label == "6-") return 55;
  if (label == "6+") return 60;
  if (label == "7") return 70;
  return 0;
}
std::string scaleLabel(int scale) {
  switch (scale) {
    case 10: return "1"; case 20: return "2"; case 30: return "3";
    case 40: return "4"; case 45: return "5-"; case 50: return "5+";
    case 55: return "6-"; case 60: return "6+"; case 70: return "7";
    default: return "?";
  }
}
// Python '%g' formatting for the M>= condition echo.
std::string fmtG(double v) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%g", v);
  return buf;
}
int kindSortPriority(const std::string& code) {
  // Python KIND_SORT_PRIORITY (smaller first); unknown = 99.
  static const struct { const char* code; int prio; } kTable[] = {
      {"00", 6},
      {"02", 3}, {"03", 3}, {"04", 3}, {"05", 3}, {"06", 3},
      {"07", 3}, {"08", 3}, {"09", 3},
      {"10", 4}, {"12", 4}, {"13", 4}, {"14", 4}, {"15", 4},
      {"16", 4}, {"17", 4}, {"18", 4}, {"19", 4}, {"20", 4},
      {"21", 4}, {"22", 4}, {"23", 4}, {"24", 4}, {"25", 4},
      {"26", 4}, {"27", 5}, {"29", 4},
      {"32", 1}, {"33", 1}, {"35", 1}, {"36", 1}, {"37", 1},
      {"38", 1}, {"39", 1},
      {"43", 2}, {"48", 2}, {"49", 2},
  };
  for (const auto& e : kTable) if (code == e.code) return e.prio;
  return 99;
}

}  // namespace

std::optional<DmCommand> parseDmCommand(const std::string& text) {
  if (text.empty()) return std::nullopt;
  std::string s = trim(text);
  if (s.empty() || s[0] != '#') return std::nullopt;
  auto tokens = splitWs(s);
  if (tokens.empty()) return std::nullopt;
  std::string head = lowerOf(tokens[0]);
  std::vector<std::string> rest(tokens.begin() + 1, tokens.end());

  auto headCount = [&](const char* prefix, std::string& digits) {
    size_t n = std::char_traits<char>::length(prefix);
    if (head.rfind(prefix, 0) != 0) return false;
    digits = head.substr(n);
    return digits.empty() || allDigits(digits);
  };

  std::string digits;
  if (headCount("#eq", digits)) {
    auto count = parseCount(digits);
    if (!count) return std::nullopt;
    DmCommand cmd;
    cmd.cmd = DmCmd::kEq;
    cmd.count = *count;
    // _dm_take_filters: leading I/M tokens, any order, once each;
    // I/M-looking but malformed -> not a command.
    bool have_i = false, have_m = false;
    size_t idx = 0;
    while (idx < rest.size()) {
      std::string low = lowerOf(rest[idx]);
      if (!have_i && low.size() >= 2 && low[0] == 'i' &&
          std::isdigit((unsigned char)low[1])) {
        std::string label = low.substr(1);
        int scale = scaleForLabel(label);
        if (scale == 0) return std::nullopt;
        cmd.min_scale = scale;
        cmd.intensity_label = label;
        have_i = true;
        ++idx;
        continue;
      }
      if (!have_m && low.size() >= 2 && low[0] == 'm' &&
          std::isdigit((unsigned char)low[1])) {
        // fullmatch m([0-9]+(\.[0-9]+)?)
        std::string num = low.substr(1);
        size_t dot = num.find('.');
        bool ok = dot == std::string::npos
                      ? allDigits(num)
                      : allDigits(num.substr(0, dot)) &&
                            allDigits(num.substr(dot + 1));
        if (!ok) return std::nullopt;
        cmd.min_mag = std::strtod(num.c_str(), nullptr);
        have_m = true;
        ++idx;
        continue;
      }
      break;
    }
    cmd.place = join(
        std::vector<std::string>(rest.begin() + idx, rest.end()), " ");
    return cmd;
  }
  if (headCount("#tsu", digits)) {
    auto count = parseCount(digits);
    if (!count) return std::nullopt;
    DmCommand cmd;
    cmd.cmd = DmCmd::kTsu;
    cmd.count = *count;
    cmd.place = join(rest, " ");
    return cmd;
  }
  if (head == "#wx") {
    DmCommand cmd;
    cmd.cmd = DmCmd::kWx;
    cmd.level = 3;  // omitted level defaults L3+ (2026-12-07)
    size_t idx = 0;
    if (!rest.empty()) {
      std::string low = lowerOf(rest[0]);
      if (low.size() >= 2 && low[0] == 'l' &&
          std::isdigit((unsigned char)low[1])) {
        if (!allDigits(low.substr(1))) return std::nullopt;
        long level = std::strtol(low.c_str() + 1, nullptr, 10);
        if (level <= 0) return std::nullopt;
        cmd.level = static_cast<int>(level);
        idx = 1;
      }
    }
    cmd.place = join(
        std::vector<std::string>(rest.begin() + idx, rest.end()), " ");
    return cmd;
  }
  if (head == "#ty") {
    if (!rest.empty()) return std::nullopt;
    DmCommand cmd;
    cmd.cmd = DmCmd::kTy;
    return cmd;
  }
  if (head == "#fld") {
    DmCommand cmd;
    cmd.cmd = DmCmd::kFld;
    cmd.place = join(rest, " ");
    return cmd;
  }
  if (head == "#vol") {
    DmCommand cmd;
    cmd.cmd = DmCmd::kVol;
    cmd.place = join(rest, " ");
    return cmd;
  }
  if (head == "#mw") {
    DmCommand cmd;
    cmd.cmd = DmCmd::kMw;
    cmd.place = join(rest, " ");
    return cmd;
  }
  return std::nullopt;
}

bool dmPlaceMatch(const std::string& place, const std::string& name_en) {
  if (place.empty()) return true;
  std::string p = lowerOf(trim(place));
  if (p.empty()) return true;
  std::string n = lowerOf(name_en);
  if (p.rfind("off ", 0) == 0)
    return n.rfind("off ", 0) == 0 && n.find(p.substr(4)) != std::string::npos;
  return n.find(p) != std::string::npos;
}

namespace {

std::vector<std::string> eqLines(const DmCommand& cmd,
                                 const DmState& state) {
  std::vector<std::string> lines;
  std::vector<std::string> sent_keys;
  for (const auto& ev : state.eq_history) {
    if (static_cast<int>(lines.size()) >= cmd.count) break;
    if (ev.code == 554) continue;
    if (ev.max_scale < cmd.min_scale) continue;
    if (!ev.has_name || !ev.mag_valid) continue;
    std::string mag = "-";
    std::optional<double> mag_val;
    if (ev.magnitude >= 0) {
      mag_val = ev.magnitude;
      if (ev.magnitude == std::floor(ev.magnitude)) {
        mag = std::to_string(static_cast<long long>(ev.magnitude));
      } else {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%.1f", ev.magnitude);
        mag = buf;
      }
    }
    if (cmd.min_mag && (!mag_val || *mag_val < *cmd.min_mag)) continue;
    std::string epi = ev.epicenter_en.empty() ? "Undetermined"
                                              : ev.epicenter_en;
    if (!dmPlaceMatch(cmd.place, epi)) continue;
    std::string key = ev.time + "|" + epi;
    if (std::find(sent_keys.begin(), sent_keys.end(), key) !=
        sent_keys.end())
      continue;
    sent_keys.push_back(key);
    lines.push_back("[[EQ HISTORY]] " + ev.time + " " + epi +
                    " | M:" + mag + " | I:" + scaleLabel(ev.max_scale));
  }
  if (lines.empty()) {
    std::vector<std::string> conds;
    if (!cmd.intensity_label.empty())
      conds.push_back("I>=" + cmd.intensity_label);
    if (cmd.min_mag) conds.push_back("M>=" + fmtG(*cmd.min_mag));
    if (!cmd.place.empty()) conds.push_back(cmd.place);
    if (!conds.empty())
      lines.push_back("[[EQ HISTORY]] No earthquakes matched: " +
                      join(conds, ", "));
    else
      lines.push_back(
          "[[EQ HISTORY]] No recent earthquakes with intensity >= 3");
  }
  return lines;
}

std::vector<std::string> wxLines(const DmCommand& cmd,
                                 const DmState& state,
                                 const std::string& now_str) {
  std::vector<std::string> area_lines;
  std::string place_low = lowerOf(cmd.place);
  for (const auto& area : state.wx_areas) {
    if (!cmd.place.empty() &&
        lowerOf(area.area_en).find(place_low) == std::string::npos)
      continue;
    std::vector<DmWxKind> kinds;
    for (const auto& k : area.kinds)
      if ((k.lv ? k.lv : 1) >= cmd.level) kinds.push_back(k);
    if (kinds.empty()) continue;
    std::stable_sort(kinds.begin(), kinds.end(),
                     [](const DmWxKind& a, const DmWxKind& b) {
                       int pa = kindSortPriority(a.code);
                       int pb = kindSortPriority(b.code);
                       if (pa != pb) return pa < pb;
                       return a.code < b.code;
                     });
    std::string line = area.area_en;
    for (const auto& k : kinds) {
      line += "|L:" + std::to_string(k.lv) + " " + k.en;
      if (!k.since.empty()) line += " since " + k.since;
    }
    area_lines.push_back(line);
  }
  if (area_lines.empty()) {
    std::vector<std::string> conds;
    if (!cmd.place.empty()) conds.push_back(cmd.place);
    conds.push_back("Level >= " + std::to_string(cmd.level));
    return {"[[WEATHER WARNING]] No active warnings: " +
            join(conds, ", ")};
  }
  std::vector<std::string> out{"[[WEATHER WARNING]] " + now_str};
  out.insert(out.end(), area_lines.begin(), area_lines.end());
  return out;
}

std::vector<std::string> tsuLines(const DmCommand& cmd,
                                  const DmState& state) {
  std::vector<std::string> out;
  int used = 0;
  std::string place_low = lowerOf(cmd.place);
  for (const auto& entry : state.tsu_history) {
    if (used >= cmd.count) break;
    if (entry.lines.empty()) continue;
    if (!cmd.place.empty()) {
      bool any = false;
      for (const auto& ln : entry.lines)
        if (lowerOf(ln).find(place_low) != std::string::npos) any = true;
      if (!any) continue;
    }
    out.insert(out.end(), entry.lines.begin(), entry.lines.end());
    ++used;
  }
  if (out.empty()) {
    std::string suffix = cmd.place.empty() ? "" : ": " + cmd.place;
    return {"[[TSUNAMI WR]] No tsunami warnings in history" + suffix};
  }
  return out;
}

// Python _dm_typhoon_compact: Position:(lat, lon) / Central
// Pressure:N hPa / Max Sustained Winds:N m/s extraction.
std::string typhoonCompact(const DmTyphoon& t) {
  const std::string& s = t.summary;
  auto between = [&](const char* open, char close) -> std::string {
    size_t a = s.find(open);
    if (a == std::string::npos) return "";
    a += std::char_traits<char>::length(open);
    size_t b = s.find(close, a);
    if (b == std::string::npos) return "";
    return s.substr(a, b - a);
  };
  std::string pos = between("Position:(", ')');
  std::string prs = between("Central Pressure:", 'h');
  std::string wind = between("Max Sustained Winds:", 'm');
  size_t comma = pos.find(',');
  if (comma == std::string::npos || !allDigits(trim(prs)) ||
      !allDigits(trim(wind)))
    return s;
  std::string lat = trim(pos.substr(0, comma));
  std::string lon = trim(pos.substr(comma + 1));
  std::string tag = t.number.empty() ? "[TY]" : "[TY No." + t.number + "]";
  return tag + " " + t.name + " | " + lat + " " + lon + " | " +
         trim(prs) + "hPa | Max " + trim(wind) + "m/s";
}

std::vector<std::string> tyLines(const DmState& state,
                                 const std::string& now_str) {
  if (state.typhoons.empty()) return {"[[TYPHOON INFO]] No active typhoons"};
  std::vector<std::string> out{"[[TYPHOON INFO]] " + now_str + " (Q.3h)"};
  for (const auto& t : state.typhoons) out.push_back(typhoonCompact(t));
  return out;
}

std::vector<std::string> fldLines(const DmCommand& cmd,
                                  const DmState& state,
                                  const std::string& now_str) {
  std::vector<DmRiver> matched;
  if (!cmd.place.empty()) {
    std::string p = lowerOf(cmd.place);
    for (const auto& r : state.rivers)
      if (lowerOf(r.river_en).find(p) != std::string::npos)
        matched.push_back(r);
    if (matched.empty())
      for (const auto& r : state.rivers)
        if (lowerOf(r.pref).find(p) != std::string::npos)
          matched.push_back(r);
  } else {
    matched = state.rivers;
  }
  if (matched.empty()) {
    std::string suffix = cmd.place.empty() ? "" : ": " + cmd.place;
    return {"[[RIVER FLOOD]] No active river flood warnings" + suffix};
  }
  std::vector<std::string> out{"[[RIVER FLOOD]] " + now_str};
  for (const auto& r : matched) {
    const char* label = r.level == 5   ? "EMERGENCY"
                        : r.level == 4 ? "URGENT"
                        : r.level == 3 ? "WARNING"
                        : r.level == 2 ? "ADVISORY"
                                       : "";
    std::string lvl = label[0] ? std::string(label) + " Level"
                               : "Level " + std::to_string(r.level);
    std::string seg = r.river_en + " | " + lvl;
    if (!r.issued_time.empty()) seg += " | since " + r.issued_time;
    out.push_back(seg);
  }
  return out;
}

std::vector<std::string> volLines(const DmCommand& cmd,
                                  const DmState& state,
                                  const std::string& now_str) {
  std::vector<std::string> out;
  std::string p = lowerOf(cmd.place);
  for (const auto& v : state.volcanoes) {
    if (!cmd.place.empty() &&
        lowerOf(v.volcano_en).find(p) == std::string::npos)
      continue;
    out.push_back("[[VOLCANO WR]] " + now_str + " | " + v.volcano_en +
                  " | Level " + std::to_string(v.level));
  }
  if (out.empty()) {
    std::string suffix = cmd.place.empty() ? "" : ": " + cmd.place;
    return {"[[VOLCANO WR]] No active volcano warnings" + suffix};
  }
  return out;
}

// #MW (2026-12-17): current marine warnings grouped by kind,
// broadcast form "[MW] <Lv.3> Storm: area | area", lines kept
// <=200 bytes by splitting the area list (same chunk rule as
// the broadcast grouping).
std::vector<std::string> mwLines(const DmCommand& cmd,
                                 const DmState& state,
                                 const std::string& now_str) {
  struct Group { std::string prefix; std::vector<std::string> areas; };
  std::vector<Group> groups;
  std::string place_low = lowerOf(cmd.place);
  for (const auto& m : state.marine) {
    if (!cmd.place.empty() &&
        lowerOf(m.area_en).find(place_low) == std::string::npos)
      continue;
    Group* g = nullptr;
    for (auto& cand : groups)
      if (cand.prefix == m.prefix) { g = &cand; break; }
    if (!g) { groups.push_back({m.prefix, {}}); g = &groups.back(); }
    g->areas.push_back(m.area_en);
  }
  if (groups.empty()) {
    std::string suffix = cmd.place.empty() ? "" : ": " + cmd.place;
    return {"[[MARINE WARNING]] No active marine warnings" + suffix};
  }
  std::vector<std::string> out{"[[MARINE WARNING]] " + now_str};
  for (const auto& g : groups) {
    std::string line = g.prefix + ": ";
    bool first = true;
    for (const auto& area : g.areas) {
      std::string add = first ? area : " | " + area;
      if (!first && line.size() + add.size() > 200) {
        out.push_back(line);
        line = g.prefix + ": " + area;
      } else {
        line += add;
      }
      first = false;
    }
    out.push_back(line);
  }
  return out;
}

}  // namespace

std::vector<std::string> buildDmReplyLines(const DmCommand& cmd,
                                           const DmState& state,
                                           const std::string& now_str) {
  switch (cmd.cmd) {
    case DmCmd::kEq: return eqLines(cmd, state);
    case DmCmd::kWx: return wxLines(cmd, state, now_str);
    case DmCmd::kTsu: return tsuLines(cmd, state);
    case DmCmd::kTy: return tyLines(state, now_str);
    case DmCmd::kFld: return fldLines(cmd, state, now_str);
    case DmCmd::kVol: return volLines(cmd, state, now_str);
    case DmCmd::kMw: return mwLines(cmd, state, now_str);
  }
  return {};
}

DmGate::Decision DmGate::check(uint32_t sender, uint32_t packet_id,
                               double now_sec) {
  if (packet_id != 0) {
    for (const auto& s : seen_)
      if (s.sender == sender && s.packet_id == packet_id)
        return Decision::kDuplicate;
    seen_.push_back({sender, packet_id, now_sec});
    while (!seen_.empty() && now_sec - seen_.front().at > 3600.0)
      seen_.erase(seen_.begin());
    while (seen_.size() > 512) seen_.erase(seen_.begin());
  }
  for (auto& l : last_) {
    if (l.sender == sender) {
      if (now_sec - l.at < 60.0) return Decision::kCooldown;
      l.at = now_sec;
      return Decision::kAccept;
    }
  }
  last_.push_back({sender, now_sec});
  // Bound memory: forget senders idle over an hour (cooldown is 60 s,
  // so this cannot change a decision).
  last_.erase(std::remove_if(last_.begin(), last_.end(),
                             [&](const Last& l) {
                               return now_sec - l.at > 3600.0;
                             }),
              last_.end());
  return Decision::kAccept;
}

namespace {
std::string esc(const std::string& s) {
  std::string out;
  for (char c : s) {
    if (c == '\\') out += "\\\\";
    else if (c == '\t') out += "\\t";
    else if (c == '\n') out += "\\n";
    else out += c;
  }
  return out;
}
std::string unesc(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\\' && i + 1 < s.size()) {
      char n = s[++i];
      out += n == 't' ? '\t' : n == 'n' ? '\n' : n;
    } else {
      out += s[i];
    }
  }
  return out;
}
std::vector<std::string> splitTab(const std::string& s) {
  std::vector<std::string> out;
  size_t i = 0;
  for (;;) {
    size_t j = s.find('\t', i);
    if (j == std::string::npos) { out.push_back(s.substr(i)); break; }
    out.push_back(s.substr(i, j - i));
    i = j + 1;
  }
  return out;
}
}  // namespace

void DmHistoryStore::addEq(DmEqEvent ev) {
  eq_.erase(std::remove_if(eq_.begin(), eq_.end(),
                           [&](const DmEqEvent& e) {
                             return e.time == ev.time &&
                                    e.epicenter_en == ev.epicenter_en;
                           }),
            eq_.end());
  eq_.insert(eq_.begin(), std::move(ev));
  if (eq_.size() > 250) eq_.resize(250);
}

void DmHistoryStore::addTsu(DmTsuEntry entry) {
  if (entry.lines.empty()) return;
  tsu_.insert(tsu_.begin(), std::move(entry));
  if (tsu_.size() > 50) tsu_.resize(50);
}

std::string DmHistoryStore::serialize() const {
  std::string out;
  for (auto it = eq_.rbegin(); it != eq_.rend(); ++it) {
    out += "EQ\t" + esc(it->time) + "\t" + esc(it->epicenter_en) + "\t" +
           (it->mag_valid ? fmtG(it->magnitude) : std::string("-")) +
           "\t" + std::to_string(it->max_scale) + "\t" +
           std::to_string(it->code) + "\n";
  }
  for (auto it = tsu_.rbegin(); it != tsu_.rend(); ++it) {
    out += "TSU\t" + esc(it->time);
    for (const auto& ln : it->lines) out += "\t" + esc(ln);
    out += "\n";
  }
  return out;
}

void DmHistoryStore::deserialize(const std::string& text) {
  clear();
  size_t i = 0;
  while (i < text.size()) {
    size_t j = text.find('\n', i);
    std::string line = text.substr(i, j == std::string::npos
                                          ? std::string::npos : j - i);
    i = j == std::string::npos ? text.size() : j + 1;
    auto f = splitTab(line);
    if (f.size() >= 6 && f[0] == "EQ") {
      DmEqEvent ev;
      ev.time = unesc(f[1]);
      ev.epicenter_en = unesc(f[2]);
      ev.has_name = !ev.epicenter_en.empty();
      ev.mag_valid = f[3] != "-";
      ev.magnitude = ev.mag_valid ? std::strtod(f[3].c_str(), nullptr) : 0;
      ev.max_scale = std::atoi(f[4].c_str());
      ev.code = std::atoi(f[5].c_str());
      addEq(ev);
    } else if (f.size() >= 3 && f[0] == "TSU") {
      DmTsuEntry e;
      e.time = unesc(f[1]);
      for (size_t k = 2; k < f.size(); ++k) e.lines.push_back(unesc(f[k]));
      addTsu(e);
    }
  }
}


std::optional<std::string> parseMsgCommand(const std::string& text) {
  if (text.size() < 4 || text[0] != '#') return std::nullopt;
  auto lower = [](char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
  };
  if (lower(text[1]) != 'm' || lower(text[2]) != 's' ||
      lower(text[3]) != 'g')
    return std::nullopt;
  if (text.size() > 4 && text[4] != ' ' && text[4] != '\t' &&
      text[4] != '\n' && text[4] != '\r')
    return std::nullopt;  // #msgx is not the command
  std::size_t begin = 4;
  while (begin < text.size() &&
         (text[begin] == ' ' || text[begin] == '\t' ||
          text[begin] == '\n' || text[begin] == '\r'))
    ++begin;
  std::size_t end = text.size();
  while (end > begin &&
         (text[end - 1] == ' ' || text[end - 1] == '\t' ||
          text[end - 1] == '\n' || text[end - 1] == '\r'))
    --end;
  return text.substr(begin, end - begin);
}

std::vector<std::string> buildMaintenanceLines(const std::string& body) {
  // Python ensure_custom_prefix: a leading [[...]] or [...] prefix
  // is kept as-is; otherwise "[[JPEQ]] " (one space) is prepended.
  // One line only (2026-12-17, YNGMT).
  if (!body.empty() && body[0] == '[') {
    std::size_t close = body.find(']');
    if (body.size() > 1 && body[1] == '[') {
      if (close != std::string::npos && close > 2 &&
          close + 1 < body.size() && body[close + 1] == ']')
        return {body};
    } else if (close != std::string::npos && close > 1) {
      return {body};
    }
  }
  return {"[[JPEQ]] " + body};
}

bool msgSenderAllowed(uint32_t sender, const std::string& allowlist) {
  if (sender == 0) return false;
  std::size_t pos = 0;
  while (pos <= allowlist.size()) {
    std::size_t comma = allowlist.find(',', pos);
    std::string part = allowlist.substr(
        pos, comma == std::string::npos ? std::string::npos
                                        : comma - pos);
    std::size_t b = part.find_first_not_of(" \t");
    std::size_t e = part.find_last_not_of(" \t");
    if (b != std::string::npos) {
      part = part.substr(b, e - b + 1);
      if (!part.empty() && part[0] == '!') part = part.substr(1);
      if (!part.empty() && part.size() <= 8) {
        uint32_t v = 0;
        bool ok = true;
        for (char c : part) {
          v <<= 4;
          if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
          else if (c >= 'a' && c <= 'f')
            v |= static_cast<uint32_t>(c - 'a' + 10);
          else if (c >= 'A' && c <= 'F')
            v |= static_cast<uint32_t>(c - 'A' + 10);
          else { ok = false; break; }
        }
        if (ok && v == sender) return true;
      }
    }
    if (comma == std::string::npos) break;
    pos = comma + 1;
  }
  return false;
}

}  // namespace jpeq_lite

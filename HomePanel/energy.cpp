#include "energy.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char ENERGY_LETTERS[ENERGY_KINDS + 1] = "EGWHT";

namespace {
const char* DEFAULT_UNIT[ENERGY_KINDS] = {"kWh", "m3", "m3", "m3", "m3?"};

// -?[0-9]+(\.[0-9]+)? or '-' (NAN). false: anything else.
bool number(const char* s, size_t n, double& out) {
  if(n == 1 && s[0] == '-') { out = NAN; return true; }
  size_t i = 0;
  if(i < n && s[i] == '-') ++i;
  const size_t intStart = i;
  while(i < n && s[i] >= '0' && s[i] <= '9') ++i;
  if(i == intStart || i - intStart > 12) return false;
  if(i < n && s[i] == '.') {
    const size_t f = ++i;
    while(i < n && s[i] >= '0' && s[i] <= '9') ++i;
    if(i == f || i - f > 6) return false;
  }
  if(i != n) return false;
  char buf[24];
  memcpy(buf, s, n); buf[n] = 0;
  out = strtod(buf, nullptr);
  return true;
}
bool unsignedField(const char* s, size_t n, uint32_t& out, size_t maxDigits = 10) {
  if(!n || n > maxDigits) return false;
  uint64_t v = 0;
  for(size_t i = 0; i < n; ++i) { if(s[i] < '0' || s[i] > '9') return false; v = v * 10 + uint64_t(s[i] - '0'); }
  if(v > 0xffffffffull) return false;
  out = uint32_t(v);
  return true;
}
// Splits at '|' (at most max fields). Returns the count; fields point into the line (not terminated).
int split(const char* line, const char** f, size_t* len, int max) {
  int n = 0;
  const char* p = line;
  for(;;) {
    const char* bar = strchr(p, '|');
    if(n == max) return max + 1;   // too many
    f[n] = p; len[n] = bar ? size_t(bar - p) : strlen(p); ++n;
    if(!bar) return n;
    p = bar + 1;
  }
}
bool eq(const char* f, size_t n, const char* w) { return strlen(w) == n && !memcmp(f, w, n); }
bool sameValue(double a, double b) { return (isnan(a) && isnan(b)) || a == b; }

bool validYmd(uint32_t ymd) {
  const uint32_t y = ymd / 10000, m = ymd / 100 % 100, d = ymd % 100;
  return y >= 2000 && y <= 2199 && m >= 1 && m <= 12 && d >= 1 && int(d) <= energyDaysIn(y * 100 + m);
}
// Days since 1970-01-01 for a civil date (H. Hinnant's algorithm).
int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = unsigned(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + int64_t(doe) - 719468;
}
void civilFromDays(int64_t z, int& y, unsigned& m, unsigned& d) {
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = unsigned(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  d = doy - (153 * mp + 2) / 5 + 1;
  m = mp < 10 ? mp + 3 : mp - 9;
  y = int(int64_t(yoe) + era * 400 + (m <= 2));
}
uint32_t thisYm(uint32_t now) { return energyYmd(now) / 100; }
uint32_t prevYm(uint32_t ym) { return ym % 100 == 1 ? (ym / 100 - 1) * 100 + 12 : ym - 1; }
uint32_t nextYm(uint32_t ym) { return ym % 100 == 12 ? (ym / 100 + 1) * 100 + 1 : ym + 1; }
const EnergyMonth* findMonth(const EnergyStore& s, uint32_t ym) {
  for(const EnergyMonth& m : s.month) if(m.ym == ym && m.state != MONTH_NONE) return &m;
  return nullptr;
}
}  // namespace

uint32_t energyYmd(uint32_t epoch) {
  int y; unsigned m, d;
  civilFromDays((int64_t(epoch) + ENERGY_TZ) / 86400, y, m, d);
  return uint32_t(y) * 10000 + m * 100 + d;
}
uint32_t energyMidnight(uint32_t epoch) { return uint32_t((int64_t(epoch) + ENERGY_TZ) / 86400 * 86400 - ENERGY_TZ); }
uint32_t energyEpochOf(uint32_t ymd) {
  return uint32_t(daysFromCivil(ymd / 10000, ymd / 100 % 100, ymd % 100) * 86400 - ENERGY_TZ);
}
int energyDaysIn(uint32_t ym) {
  static const int DAYS[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const uint32_t y = ym / 100, m = ym % 100;
  if(m < 1 || m > 12) return 0;
  return DAYS[m - 1] + (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0));
}

void energyClear(EnergyStore& s) { memset(&s, 0, sizeof(s)); }

EnergyEvent energyLine(EnergyStore& s, const char* line) {
  EnergyEvent e = {};
  const bool elog = !strncmp(line, "ELOG|", 5), eday = !strncmp(line, "EDAY|", 5), en = !strncmp(line, "ENERGY|", 7);
  if(!elog && !eday && !en) return e;
  e.handled = true;
  const char* f[9]; size_t n[9];
  const int count = split(line, f, n, 8);
  if(count > 8 || count < 3) return e;
  if(elog || eday) {
    if(eq(f[1], n[1], "END") && count == 3) { e.done = elog ? DONE_ELOG : DONE_EDAY; return e; }
    if(eq(f[1], n[1], "FAIL") && count == 3) {
      e.done = elog ? DONE_ELOG : DONE_EDAY; e.fail = true; e.busy = eq(f[2], n[2], "busy"); return e;
    }
    if(!eq(f[1], n[1], "S") || count != 8) return e;
    uint32_t key;
    double v[ENERGY_KINDS];
    if(!unsignedField(f[2], n[2], key)) return e;
    for(int k = 0; k < ENERGY_KINDS; ++k) if(!number(f[3 + k], n[3 + k], v[k])) return e;
    if(elog) {
      if(key < 1500000000u) return e;   // before 2017: no clock
      int i = s.logN;
      while(i > 0 && s.log[i - 1].at > key) --i;
      if(i > 0 && s.log[i - 1].at == key) {   // the same sample again
        EnergySample& old = s.log[i - 1];
        bool same = true;
        for(int k = 0; k < ENERGY_KINDS; ++k) same = same && sameValue(old.v[k], v[k]);
        if(same) return e;
        memcpy(old.v, v, sizeof(v));
      } else {
        if(s.logN == ENERGY_LOG_MAX) {   // full: the oldest goes
          if(i == 0) return e;            // older than everything kept
          memmove(&s.log[0], &s.log[1], sizeof(EnergySample) * size_t(s.logN - 1));
          --s.logN; --i;
        }
        memmove(&s.log[i + 1], &s.log[i], sizeof(EnergySample) * size_t(s.logN - i));
        s.log[i].at = key; memcpy(s.log[i].v, v, sizeof(v));
        ++s.logN;
      }
    } else {
      if(!validYmd(key)) return e;
      int i = s.dayN;
      while(i > 0 && s.day[i - 1].ymd > key) --i;
      if(i > 0 && s.day[i - 1].ymd == key) {
        EnergyDay& old = s.day[i - 1];
        bool same = true;
        for(int k = 0; k < ENERGY_KINDS; ++k) same = same && sameValue(old.v[k], v[k]);
        if(same) return e;
        memcpy(old.v, v, sizeof(v));
      } else {
        if(s.dayN == ENERGY_DAY_MAX) {
          if(i == 0) return e;
          memmove(&s.day[0], &s.day[1], sizeof(EnergyDay) * size_t(s.dayN - 1));
          --s.dayN; --i;
        }
        memmove(&s.day[i + 1], &s.day[i], sizeof(EnergyDay) * size_t(s.dayN - i));
        s.day[i].ymd = key; memcpy(s.day[i].v, v, sizeof(v));
        ++s.dayN;
      }
    }
    e.changed = true; ++s.version;
    return e;
  }
  // ENERGY|<yyyymm>|...
  uint32_t ym;
  if(n[1] != 6 || !unsignedField(f[1], n[1], ym) || !validYmd(ym * 100 + 1)) return e;
  e.ym = ym;
  const bool end = eq(f[2], n[2], "END") && count == 4, fail = eq(f[2], n[2], "FAIL") && count == 4;
  int k = -1;
  double use = NAN, meter = NAN;
  if(!end && !fail) {   // a value line: checked whole before anything is kept
    if(count != 6 || n[2] != 1) return e;
    const char* at = strchr(ENERGY_LETTERS, f[2][0]);
    if(!at || !*at) return e;
    k = int(at - ENERGY_LETTERS);
    if(!number(f[3], n[3], use) || !number(f[4], n[4], meter) || n[5] == 0 || n[5] >= sizeof(s.month[0].unit[0])) return e;
    for(size_t i = 0; i < n[5]; ++i) if(f[5][i] <= ' ' || f[5][i] > '~') return e;
  }
  EnergyMonth* m = nullptr;
  for(EnergyMonth& x : s.month) if(x.ym == ym) m = &x;
  if(!m) {
    if(fail) { e.done = DONE_ENERGY; e.fail = true; e.busy = eq(f[3], n[3], "busy"); return e; }   // nothing kept for it
    m = s.month[0].ym <= s.month[1].ym ? &s.month[0] : &s.month[1];   // the older slot goes
    memset(m, 0, sizeof(*m));
    m->ym = ym;
    for(int i = 0; i < ENERGY_KINDS; ++i) { m->use[i] = m->meter[i] = NAN; }
  }
  if(end) {
    e.done = DONE_ENERGY;
    if(m->state != MONTH_DONE) { m->state = MONTH_DONE; e.changed = true; ++s.version; }
    return e;
  }
  if(fail) {
    e.done = DONE_ENERGY; e.fail = true; e.busy = eq(f[3], n[3], "busy");
    if(m->state == MONTH_NONE) { m->state = MONTH_FAILED; }
    return e;
  }
  m->use[k] = use; m->meter[k] = meter;
  memcpy(m->unit[k], f[5], n[5]); m->unit[k][n[5]] = 0;
  if(m->state != MONTH_DONE) m->state = MONTH_PARTIAL;
  e.changed = true; ++s.version;
  return e;
}

void energyView(const EnergyStore& s, int k, uint32_t now, EnergyView& v) {
  v = EnergyView{};
  v.latest = v.today = v.rate = v.monthStart = v.base = v.monthUse = v.dailyAvg = v.forecast = v.lastMonth = NAN;
  const uint32_t ym = thisYm(now), midnight = energyMidnight(now), monthEpoch = energyEpochOf(ym * 100 + 1);
  const EnergyMonth* cur = findMonth(s, ym);
  snprintf(v.unit, sizeof(v.unit), "%s", cur && cur->unit[k][0] ? cur->unit[k] : DEFAULT_UNIT[k]);

  // newest sample, today, changes
  const EnergySample* prev = nullptr;          // the sample before, with a value
  const EnergySample* lastBefore = nullptr;    // the last one before midnight
  const EnergySample* firstAfter = nullptr;    // the first one from midnight on
  uint32_t changeAt[2] = {0, 0}; double changeV[2] = {NAN, NAN};
  for(int i = 0; i < s.logN; ++i) {
    const EnergySample& x = s.log[i];
    if(isnan(x.v[k]) || x.at > now + 600) continue;   // a clock far ahead: not yet
    if(x.at < midnight) lastBefore = &x; else if(!firstAfter) firstAfter = &x;
    if(prev && x.v[k] != prev->v[k]) {
      changeAt[0] = changeAt[1]; changeV[0] = changeV[1];
      changeAt[1] = x.at; changeV[1] = x.v[k];
    }
    v.stale = prev && x.v[k] == prev->v[k];
    prev = &x;
  }
  if(prev) { v.latest = prev->v[k]; v.latestAt = prev->at; }
  v.changedAt = changeAt[1];
  if(prev && prev->at >= midnight) {
    const EnergySample* from = lastBefore ? lastBefore : firstAfter;
    v.today = v.latest - from->v[k];
    v.todayReset = v.today < 0;
  }
  if(changeAt[0] && changeAt[1] > changeAt[0])
    v.rate = (changeV[1] - changeV[0]) / (double(changeAt[1] - changeAt[0]) / 3600.0);

  // this month
  if(cur && !isnan(cur->meter[k]) && !isnan(cur->use[k])) v.monthStart = cur->meter[k] - cur->use[k];
  double nowValue = v.latest;
  if(isnan(nowValue) || v.latestAt < monthEpoch) {   // no sample this month: the newest day of it
    nowValue = NAN;
    for(int i = s.dayN - 1; i >= 0; --i)
      if(s.day[i].ymd / 100 == ym && !isnan(s.day[i].v[k])) { nowValue = s.day[i].v[k]; break; }
  }
  v.base = v.monthStart;
  if(isnan(v.base)) {   // the first record of the month
    for(int i = 0; i < s.dayN; ++i)
      if(s.day[i].ymd / 100 == ym && !isnan(s.day[i].v[k])) { v.base = s.day[i].v[k]; break; }
    if(isnan(v.base))
      for(int i = 0; i < s.logN; ++i)
        if(s.log[i].at >= monthEpoch && !isnan(s.log[i].v[k])) { v.base = s.log[i].v[k]; break; }
    v.fromFirst = !isnan(v.base);
  }
  if(!isnan(nowValue) && !isnan(v.base)) v.monthUse = nowValue - v.base;

  // daily average: EDAY of today .. 7 days back
  const EnergyDay* newest = nullptr; const EnergyDay* oldest = nullptr;
  const uint32_t oldestKey = energyYmd(midnight - 7 * 86400), todayKey = energyYmd(now);
  bool fell = false;   // the meter went down inside the window (reset, replaced): no average, no forecast
  for(int i = 0; i < s.dayN; ++i) {
    const EnergyDay& d = s.day[i];
    if(d.ymd < oldestKey || d.ymd > todayKey || isnan(d.v[k])) continue;
    if(!oldest) oldest = &d;
    if(newest && d.v[k] < newest->v[k]) fell = true;
    newest = &d;
  }
  if(newest && !isnan(v.latest) && v.latestAt >= energyEpochOf(newest->ymd) && v.latest < newest->v[k]) fell = true;
  if(newest && oldest && !fell) {
    const double days = double(energyEpochOf(newest->ymd) - energyEpochOf(oldest->ymd)) / 86400.0;
    if(days >= 2) v.dailyAvg = (newest->v[k] - oldest->v[k]) / days;
  }
  if(!isnan(v.monthUse) && !isnan(v.dailyAvg)) {
    const uint32_t end = energyEpochOf(nextYm(ym) * 100 + 1);
    const double left = end > now ? double(end - now) / 86400.0 : 0;
    v.forecast = v.monthUse + v.dailyAvg * left;
  }
  const EnergyMonth* last = findMonth(s, prevYm(ym));
  if(last) v.lastMonth = last->use[k];
}

int energyGraph(const EnergyStore& s, int k, uint32_t now, const EnergyView& v, EnergyPoint* out, int cap) {
  if(isnan(v.base) || cap < 2) return 0;
  const uint32_t ym = thisYm(now), monthEpoch = energyEpochOf(ym * 100 + 1);
  int n = 0;
  float lastX = -1;
  bool first = true;
  if(!isnan(v.monthStart)) { out[n++] = {0, 0, false}; lastX = 0; }
  for(int i = 0; i < s.dayN && n < cap - 1; ++i) {
    const EnergyDay& d = s.day[i];
    if(d.ymd / 100 != ym || isnan(d.v[k])) continue;
    const float x = float(d.ymd % 100 - 1);
    if(x <= lastX && n) { first = false; continue; }   // day 1's own sample: the start is known
    out[n++] = {x, float(d.v[k] - v.base), first && !isnan(v.monthStart) && x > 0};
    first = false; lastX = x;
  }
  if(!isnan(v.latest) && v.latestAt >= monthEpoch && v.latestAt <= now + 600) {
    const float x = float(double(v.latestAt - monthEpoch) / 86400.0);
    if(x > lastX) out[n++] = {x, float(v.latest - v.base), first && !isnan(v.monthStart)};
  }
  return n;
}

void energyStart(EnergyRequests& r, uint8_t skip) { r = EnergyRequests{}; r.active = true; r.skip = skip; }
void energyMonthTurned(EnergyStore& s, uint32_t now) {
  const uint32_t last = prevYm(thisYm(now));
  for(EnergyMonth& m : s.month) if(m.ym == last && m.state == MONTH_DONE) m.state = MONTH_PARTIAL;
}
uint8_t energyMissing(const EnergyStore& s, const EnergyCaps& caps, uint32_t now) {
  uint8_t missing = 0;
  if(caps.eday) {
    const uint32_t key = energyYmd(now - 3900);   // from 01:05 on: today
    bool have = false;
    for(int i = s.dayN - 1; i >= 0 && s.day[i].ymd >= key; --i) have = have || s.day[i].ymd == key;
    if(!have) missing |= 1 << 1;
  }
  if(caps.energy) {
    const uint32_t ym = thisYm(now);
    const EnergyMonth* a = findMonth(s, ym); const EnergyMonth* b = findMonth(s, prevYm(ym));
    if(!a || a->state != MONTH_DONE) missing |= 1 << 2;
    if(!b || b->state != MONTH_DONE) missing |= 1 << 3;
  }
  return missing;
}

bool energyNext(EnergyRequests& r, const EnergyStore& s, const EnergyCaps& caps, uint32_t ms, uint32_t now, char* out, size_t cap) {
  if(!r.active) return false;
  if(r.waiting) {
    if(ms - r.sentMs < 15000) return false;
    r.waiting = false; r.retried = false; r.retryMs = 0; ++r.step;   // no answer: the next one
  }
  if(r.retryMs && int32_t(ms - r.retryMs) < 0) return false;
  for(;; ++r.step, r.retried = false, r.retryMs = 0) {
    const uint32_t ym = thisYm(now);
    if(r.step < 4 && (r.skip >> r.step & 1)) continue;
    switch(r.step) {
      case 0: if(!caps.elog) continue;
        snprintf(out, cap, "ELOG|%lu", (unsigned long)(s.logN ? s.log[s.logN - 1].at : 0)); return true;
      case 1: if(!caps.eday) continue;
        snprintf(out, cap, "EDAY|%lu", (unsigned long)(s.dayN ? s.day[s.dayN - 1].ymd : 0)); return true;
      case 2: if(!caps.energy) continue;
        r.ym = ym; snprintf(out, cap, "ENERGY|%lu|%02lu", (unsigned long)(ym / 100), (unsigned long)(ym % 100)); return true;
      case 3: if(!caps.energy) continue;
        r.ym = prevYm(ym); snprintf(out, cap, "ENERGY|%lu|%02lu", (unsigned long)(r.ym / 100), (unsigned long)(r.ym % 100)); return true;
      default: r.active = false; return false;
    }
  }
}
void energySent(EnergyRequests& r, uint32_t ms) { r.waiting = true; r.sentMs = ms; r.retryMs = 0; }
void energyAnswer(EnergyRequests& r, const EnergyEvent& e, uint32_t ms) {
  if(!r.active || !r.waiting || e.done == DONE_NONE) return;
  const EnergyDone want = r.step == 0 ? DONE_ELOG : r.step == 1 ? DONE_EDAY : DONE_ENERGY;
  if(e.done != want || (want == DONE_ENERGY && e.ym != r.ym)) return;   // not the answer we wait for
  r.waiting = false;
  if(e.fail && e.busy && !r.retried) { r.retried = true; r.retryMs = (ms + 10000) | 1; return; }
  ++r.step; r.retried = false; r.retryMs = 0;
}

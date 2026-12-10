// Energy tab data (LANcap reads the complex server's meter page for us; lines agreed with the LANcap and Android
// sessions, 2026-12-10). No Arduino here: tools/test_energy.py builds it on the PC.
//   ELOG|S|<read epoch>|E|G|W|H|T   cumulative meter values every ~10 min ('-' = not read), ELOG|END|<n>, ELOG|FAIL|<why>
//   EDAY|S|<yyyymmdd>|E|G|W|H|T     the day's first sample (read 00:00-01:00 KST), EDAY|END|<n>, EDAY|FAIL|<why>
//   ENERGY|<yyyymm>|<E|G|W|H|T>|<use>|<meter>|<unit>, ENERGY|<yyyymm>|END|<n>, ENERGY|<yyyymm>|FAIL|<why>
// Meter values are cumulative across months (a lower value = the meter was reset or replaced). The server page has
// no update time: a value "changed at" the first sample that shows it. Units: E kWh, G/W/H m3, T m3? (unconfirmed).
// The calculations match the Android tab app (same definitions, same numbers on both screens).
#pragma once
#include <stddef.h>
#include <stdint.h>

constexpr int ENERGY_KINDS = 5;                 // E G W H T
extern const char ENERGY_LETTERS[ENERGY_KINDS + 1];   // "EGWHT"
constexpr int ENERGY_LOG_MAX = 320;             // LANcap keeps ~288 (2 days at 10 min)
constexpr int ENERGY_DAY_MAX = 72;              // LANcap keeps ~62 days
constexpr int32_t ENERGY_TZ = 9 * 3600;         // Korea: no daylight saving

struct EnergySample { uint32_t at; double v[ENERGY_KINDS]; };     // NAN: not read
struct EnergyDay { uint32_t ymd; double v[ENERGY_KINDS]; };
enum : uint8_t { MONTH_NONE, MONTH_PARTIAL, MONTH_DONE, MONTH_FAILED };
struct EnergyMonth { uint32_t ym; uint8_t state; double use[ENERGY_KINDS], meter[ENERGY_KINDS]; char unit[ENERGY_KINDS][6]; };

// Plain data (zero = empty): the panel puts it in PSRAM.
struct EnergyStore {
  EnergySample log[ENERGY_LOG_MAX]; int logN;
  EnergyDay day[ENERGY_DAY_MAX]; int dayN;
  EnergyMonth month[3];   // this month, the last one and the past month being asked (the oldest slot goes)
  uint32_t version;   // changes with every new value (redraw)
};
void energyClear(EnergyStore& s);

// What a line was. done: the end (or failure) of an ELOG / EDAY / ENERGY answer.
enum EnergyDone : uint8_t { DONE_NONE, DONE_ELOG, DONE_EDAY, DONE_ENERGY };
struct EnergyEvent { bool handled, changed; EnergyDone done; bool fail, busy; uint32_t ym; };
EnergyEvent energyLine(EnergyStore& s, const char* line);

// Calendar (KST)
uint32_t energyYmd(uint32_t epoch);           // yyyymmdd
uint32_t energyMidnight(uint32_t epoch);      // epoch of that day's 00:00
uint32_t energyEpochOf(uint32_t ymd);         // 00:00 of yyyymmdd
int energyDaysIn(uint32_t ym);                // days in yyyymm

// One kind at time `now`. NAN = not known.
struct EnergyView {
  double latest; uint32_t latestAt;    // newest sample
  double today; bool todayReset;       // latest - (last before midnight, else first after)
  double rate; uint32_t rateFrom, rateTo;   // per hour between the last two changes
  uint32_t changedAt;                  // the last change seen (0: none)
  bool stale;                          // the newest two samples are equal: "갱신 없음"
  double monthStart;                   // day 1 00:00 = ENERGY meter - use of this month
  double base;                         // what this month's graph starts from (monthStart, else the first record)
  bool fromFirst;                      // no monthStart: the month counts from the first record
  double monthUse;                     // now - base
  double dailyAvg;                     // NAN: "자료 부족"
  double forecast;                     // monthUse + dailyAvg x days left (fractional)
  double lastMonth;                    // ENERGY of last month: use
  char unit[6];
};
void energyView(const EnergyStore& s, int kind, uint32_t now, EnergyView& v);

// This month's line for the graph: x = days since day 1 00:00, y = use since v.base.
// estimate: the segment that ends at this point is a guess (from the day-1 value to the first record).
struct EnergyPoint { float x, y; bool estimate; };
int energyGraph(const EnergyStore& s, int kind, uint32_t now, const EnergyView& v, EnergyPoint* out, int cap);

// Requests, one at a time, after each connect (CAPS) and each new day: ELOG|<latest epoch or 0>,
// EDAY|<latest yyyymmdd or 0>, ENERGY|<this month>, ENERGY|<last month>. 15 s without an answer: the next one;
// FAIL|busy: once more after 10 s.
struct EnergyCaps { bool elog, eday, energy; };
struct EnergyRequests { bool active, waiting, retried; uint8_t step, skip; uint32_t sentMs, retryMs; uint32_t ym; };
// skip: bit n set = step n is not asked this round (0 ELOG, 1 EDAY, 2 this month, 3 last month).
void energyStart(EnergyRequests& r, uint8_t skip = 0);
// What is still missing at `now`, as step bits (same numbering): no EDAY for today (looked for from 01:05, when
// LANcap has the day's first sample), a month that did not answer in full. Asked again every 30 min while the link
// stays up (the panel's own timer); ELOG is never missing (LANcap pushes it).
// The month turned: last month's figures were read while it still ran, so they count as missing until read again.
void energyMonthTurned(EnergyStore& s, uint32_t now);
uint8_t energyMissing(const EnergyStore& s, const EnergyCaps& caps, uint32_t now);
// The command to send now, if any (nothing changes until energySent).
bool energyNext(EnergyRequests& r, const EnergyStore& s, const EnergyCaps& caps, uint32_t ms, uint32_t now, char* out, size_t cap);
void energySent(EnergyRequests& r, uint32_t ms);
void energyAnswer(EnergyRequests& r, const EnergyEvent& e, uint32_t ms);

// ---------- the report: past months, daily / monthly / yearly / seasonal figures (same definitions as the tab app) ----------
// Past months are asked one at a time (ENERGY|<yyyy>|<mm>, up to 36 months back) and kept on the panel; a month is
// asked once. Two months in a row without data on the server: nothing before them is asked.
constexpr int ENERGY_HIST_MAX = 40;
constexpr uint32_t ENERGY_HIST_MAGIC = 0x45483031;   // "EH01"
enum : uint8_t { HIST_NONE, HIST_DATA, HIST_EMPTY };
struct EnergyHistMonth { uint32_t ym; uint8_t state; float use[ENERGY_KINDS]; };   // NAN: not known
struct EnergyHist { uint32_t magic; int32_t n; EnergyHistMonth m[ENERGY_HIST_MAX]; };   // plain data, oldest first
void energyHistClear(EnergyHist& h);
bool energyHistValid(const EnergyHist& h);   // what was read back from storage
// After ENERGY|<ym>|END for a month before the one under way: its figures into h. true: h changed (save it).
bool energyHistCommit(EnergyHist& h, const EnergyStore& s, uint32_t ym, uint32_t now);
// Use of a past month: h, else what the store holds for it. NAN: not known (also a negative figure).
double energyHistUse(const EnergyHist& h, const EnergyStore& s, int kind, uint32_t ym);
struct EnergyHistReq { bool waiting, sentAny; uint8_t fails; uint32_t ym, sentMs, failedYm; };   // failedYm: months from it on are left for later
// The month to ask now, if any (11 s apart, 15 s for an answer, at most 4 failures until energyHistReset).
bool energyHistNext(EnergyHistReq& r, const EnergyHist& h, uint32_t ms, uint32_t now, char* out, size_t cap);
void energyHistSent(EnergyHistReq& r, uint32_t ms);
void energyHistAnswer(EnergyHistReq& r, const EnergyEvent& e);
inline void energyHistReset(EnergyHistReq& r) { r = EnergyHistReq{}; }

// A meter the server posts once a day, just after midnight (the day before's use arrives then): every change since
// midnight came within the first hour. settled: six hours of samples show it and yesterday was the same, or a later
// change today rules it out.
void energyPosted(const EnergyStore& s, int kind, uint32_t now, bool& posted, bool& settled);

// The month under way: use so far and its end. In EnergyView terms.
//   soFar: from the samples when the month's start is known, else the server's figure for the month.
//   estimate: v.forecast (the last 7 days' average); without it, once two days have passed, soFar at the same pace
//   over the whole month (simple = true). NAN: not known.
struct EnergyEstimate { double soFar, estimate; bool simple; };
EnergyEstimate energyEstimate(const EnergyStore& s, int kind, uint32_t now, const EnergyView& v);

struct EnergyDayUse { uint32_t ymd; double use; bool partial; };   // partial: today
constexpr int ENERGY_DAYS_SHOWN = 30, ENERGY_MONTHS_SHOWN = 13, ENERGY_YEARS_SHOWN = 4, ENERGY_SEASONS_SHOWN = 4;
struct EnergyDaily {
  EnergyDayUse d[ENERGY_DAYS_SHOWN]; int n;
  double avg, weekdayAvg, weekendAvg, byWeekday[7];   // full days only; byWeekday: 0 = Monday .. 6 = Sunday
  int maxI, minI;                                     // index into d, -1: none
};
// The last n days up to today, oldest first. A day's use = the next day's start - its own; today's = todayUse (as
// the summary shows it). posted: each day takes the next day's difference, yesterday takes todayUse, today has none.
void energyDaily(const EnergyStore& s, int kind, uint32_t now, int n, bool posted, double todayUse, EnergyDaily& out);
int energyWeekday(uint32_t ymd);   // 0 = Monday .. 6 = Sunday

struct EnergyMonthUse { uint32_t ym; double use; bool partial; };   // partial: the month under way (use so far)
struct EnergyMonthly {
  EnergyMonthUse m[ENERGY_MONTHS_SHOWN]; double prevYear[ENERGY_MONTHS_SHOWN]; int n;
  double sum12, avg12;        // the last 12 full months (sum only when all 12 are known)
  int maxI, minI;
  double vsLastMonth;         // last full month against the one before, ratio - 1
  double vsLastYear;          // last full month against the same month a year before
};
void energyMonthly(const EnergyHist& h, const EnergyStore& s, int kind, uint32_t now, double soFar, int n, EnergyMonthly& out);

struct EnergyYearUse { int year; double use; int months; bool partial; };
// Calendar years with at least one known month, oldest first. Returns the count.
int energyYearly(const EnergyHist& h, const EnergyStore& s, int kind, uint32_t now, double soFar, int years, EnergyYearUse* out);
// January .. the last finished month, this year and last (NAN: a month of it is not known, or it is January).
void energyYearToLastMonth(const EnergyHist& h, const EnergyStore& s, int kind, uint32_t now, double& thisYear, double& lastYear);
// season: 0 spring (Mar-May), 1 summer, 2 autumn, 3 winter (Dec-Feb, named by December's year).
struct EnergySeasonUse { int year, season; double use, prev; int months; };   // prev: the same season a year before
void energySeasons(const EnergyHist& h, const EnergyStore& s, int kind, uint32_t now, double soFar, int n, EnergySeasonUse* out);
uint32_t energyAddMonths(uint32_t ym, int n);

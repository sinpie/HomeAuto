// PC harness for HomePanel/energy.cpp (driven by tools/test_energy.py). One command per stdin line, one answer line.
//   CLEAR | LINE <text> | VIEW <kind> <now> | GRAPH <kind> <now> | YMD <epoch> | EPOCH <ymd> | DAYS <ym>
//   START | NEXT <ms> <now> <caps: 3 digits elog eday energy> | SENT <ms> | ANSWER <ms> (the last LINE's event)
#include "../HomePanel/energy.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>

namespace {
std::string num(double v) {
  if(std::isnan(v)) return "nan";
  char b[32]; snprintf(b, sizeof(b), "%.4f", v);
  return b;
}
}  // namespace

int main() {
  std::unique_ptr<EnergyStore> s(new EnergyStore());
  energyClear(*s);
  EnergyRequests r = {};
  std::unique_ptr<EnergyHist> h(new EnergyHist());
  energyHistClear(*h);
  EnergyHistReq hr = {};
  EnergyEvent last = {};
  std::string raw;
  while(std::getline(std::cin, raw)) {
    if(!raw.empty() && raw.back() == 13) raw.pop_back();   // Python on Windows writes CR LF
    std::istringstream in(raw);
    std::string cmd; in >> cmd;
    if(cmd == "CLEAR") { energyClear(*s); r = {}; energyHistClear(*h); hr = {}; std::cout << "ok\n"; }
    else if(cmd == "LINE") {
      std::string t; std::getline(in, t); if(!t.empty() && t[0] == ' ') t.erase(0, 1);
      last = energyLine(*s, t.c_str());
      std::cout << last.handled << " " << last.changed << " " << int(last.done) << " " << last.fail << " " << last.busy
                << " " << last.ym << " " << s->logN << " " << s->dayN << "\n";
    } else if(cmd == "VIEW") {
      int k; unsigned long now; in >> k >> now;
      EnergyView v; energyView(*s, k, uint32_t(now), v);
      std::cout << "latest=" << num(v.latest) << " at=" << v.latestAt << " today=" << num(v.today) << " reset=" << v.todayReset
                << " rate=" << num(v.rate) << " changed=" << v.changedAt << " stale=" << v.stale
                << " start=" << num(v.monthStart) << " base=" << num(v.base) << " first=" << v.fromFirst
                << " month=" << num(v.monthUse) << " avg=" << num(v.dailyAvg) << " forecast=" << num(v.forecast)
                << " last=" << num(v.lastMonth) << " unit=" << v.unit << "\n";
    } else if(cmd == "GRAPH") {
      int k; unsigned long now; in >> k >> now;
      EnergyView v; energyView(*s, k, uint32_t(now), v);
      EnergyPoint p[64];
      const int n = energyGraph(*s, k, uint32_t(now), v, p, 64);
      std::string o;
      for(int i = 0; i < n; ++i) o += " " + num(p[i].x) + "," + num(p[i].y) + (p[i].estimate ? "e" : "");
      std::cout << n << o << "\n";
    } else if(cmd == "YMD") { unsigned long e; in >> e; std::cout << energyYmd(uint32_t(e)) << " " << energyMidnight(uint32_t(e)) << "\n"; }
    else if(cmd == "EPOCH") { unsigned long d; in >> d; std::cout << energyEpochOf(uint32_t(d)) << "\n"; }
    else if(cmd == "DAYS") { unsigned long m; in >> m; std::cout << energyDaysIn(uint32_t(m)) << "\n"; }
    else if(cmd == "START") { unsigned skip = 0; in >> skip; energyStart(r, uint8_t(skip)); std::cout << "ok\n"; }
    else if(cmd == "TURNED") { unsigned long now; in >> now; energyMonthTurned(*s, uint32_t(now)); std::cout << "ok\n"; }
    else if(cmd == "MISSING") {
      unsigned long now; std::string c; in >> now >> c;
      const EnergyCaps caps = {c[0] == '1', c[1] == '1', c[2] == '1'};
      std::cout << int(energyMissing(*s, caps, uint32_t(now))) << "\n";
    }
    else if(cmd == "NEXT") {
      unsigned long ms, now; std::string c; in >> ms >> now >> c;
      const EnergyCaps caps = {c[0] == '1', c[1] == '1', c[2] == '1'};
      char out[64];
      std::cout << (energyNext(r, *s, caps, uint32_t(ms), uint32_t(now), out, sizeof(out)) ? out : "-") << "\n";
    } else if(cmd == "SENT") { unsigned long ms; in >> ms; energySent(r, uint32_t(ms)); std::cout << "ok\n"; }
    else if(cmd == "ANSWER") { unsigned long ms; in >> ms; energyAnswer(r, last, uint32_t(ms)); std::cout << int(r.step) << " " << r.active << "\n"; }
    else if(cmd == "HCLEAR") { energyHistClear(*h); hr = {}; std::cout << "ok\n"; }
    else if(cmd == "HCOMMIT") { unsigned long ym, now; in >> ym >> now; std::cout << energyHistCommit(*h, *s, uint32_t(ym), uint32_t(now)) << " " << h->n << " " << energyHistValid(*h) << "\n"; }
    else if(cmd == "HUSE") { int k; unsigned long ym; in >> k >> ym; std::cout << num(energyHistUse(*h, *s, k, uint32_t(ym))) << "\n"; }
    else if(cmd == "HNEXT") {
      unsigned long ms, now; in >> ms >> now;
      char out[64];
      std::cout << (energyHistNext(hr, *h, uint32_t(ms), uint32_t(now), out, sizeof(out)) ? out : "-") << "\n";
    } else if(cmd == "HSENT") { unsigned long ms; in >> ms; energyHistSent(hr, uint32_t(ms)); std::cout << "ok\n"; }
    else if(cmd == "HANSWER") { energyHistAnswer(hr, last); std::cout << hr.waiting << " " << int(hr.fails) << "\n"; }
    else if(cmd == "POSTED") {
      int k; unsigned long now; in >> k >> now;
      bool posted, settled; energyPosted(*s, k, uint32_t(now), posted, settled);
      std::cout << posted << " " << settled << "\n";
    } else if(cmd == "EST") {
      int k; unsigned long now; in >> k >> now;
      EnergyView v; energyView(*s, k, uint32_t(now), v);
      const EnergyEstimate e = energyEstimate(*s, k, uint32_t(now), v);
      std::cout << num(e.soFar) << " " << num(e.estimate) << " " << e.simple << "\n";
    } else if(cmd == "DAILY") {
      int k, n, posted; unsigned long now; std::string today; in >> k >> now >> n >> posted >> today;
      std::unique_ptr<EnergyDaily> d(new EnergyDaily());
      energyDaily(*s, k, uint32_t(now), n, posted != 0, today == "nan" ? NAN : atof(today.c_str()), *d);
      std::string o;
      for(int i = 0; i < d->n; ++i) o += " " + std::to_string(d->d[i].ymd) + ":" + num(d->d[i].use) + (d->d[i].partial ? "p" : "");
      std::cout << "avg=" << num(d->avg) << " wd=" << num(d->weekdayAvg) << " we=" << num(d->weekendAvg) << " max=" << d->maxI
                << " min=" << d->minI << " mon=" << num(d->byWeekday[0]) << " sun=" << num(d->byWeekday[6]) << " |" << o << "\n";
    } else if(cmd == "WEEKDAY") { unsigned long d; in >> d; std::cout << energyWeekday(uint32_t(d)) << "\n"; }
    else if(cmd == "MONTHLY") {
      int k, n; unsigned long now; std::string sf; in >> k >> now >> sf >> n;
      EnergyMonthly m; energyMonthly(*h, *s, k, uint32_t(now), sf == "nan" ? NAN : atof(sf.c_str()), n, m);
      std::string o;
      for(int i = 0; i < m.n; ++i) o += " " + std::to_string(m.m[i].ym) + ":" + num(m.m[i].use) + (m.m[i].partial ? "p" : "") + "/" + num(m.prevYear[i]);
      std::cout << "sum=" << num(m.sum12) << " avg=" << num(m.avg12) << " max=" << m.maxI << " min=" << m.minI
                << " vm=" << num(m.vsLastMonth) << " vy=" << num(m.vsLastYear) << " |" << o << "\n";
    } else if(cmd == "YEARLY") {
      int k, years; unsigned long now; std::string sf; in >> k >> now >> sf >> years;
      EnergyYearUse y[8];
      const int n = energyYearly(*h, *s, k, uint32_t(now), sf == "nan" ? NAN : atof(sf.c_str()), years, y);
      double a, b; energyYearToLastMonth(*h, *s, k, uint32_t(now), a, b);
      std::string o;
      for(int i = 0; i < n; ++i) o += " " + std::to_string(y[i].year) + ":" + num(y[i].use) + ":" + std::to_string(y[i].months) + (y[i].partial ? "p" : "");
      std::cout << "ytd=" << num(a) << " last=" << num(b) << " |" << o << "\n";
    } else if(cmd == "SEASONS") {
      int k, n; unsigned long now; std::string sf; in >> k >> now >> sf >> n;
      EnergySeasonUse q[8];
      energySeasons(*h, *s, k, uint32_t(now), sf == "nan" ? NAN : atof(sf.c_str()), n, q);
      std::string o;
      for(int i = 0; i < n; ++i) o += " " + std::to_string(q[i].year) + "-" + std::to_string(q[i].season) + ":" + num(q[i].use) + ":" + std::to_string(q[i].months) + "/" + num(q[i].prev);
      std::cout << o.substr(o.empty() ? 0 : 1) << "\n";
    }
    else std::cout << "?\n";
    std::cout.flush();
  }
  return 0;
}

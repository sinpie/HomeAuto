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
  EnergyEvent last = {};
  std::string raw;
  while(std::getline(std::cin, raw)) {
    if(!raw.empty() && raw.back() == 13) raw.pop_back();   // Python on Windows writes CR LF
    std::istringstream in(raw);
    std::string cmd; in >> cmd;
    if(cmd == "CLEAR") { energyClear(*s); r = {}; std::cout << "ok\n"; }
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
    else std::cout << "?\n";
    std::cout.flush();
  }
  return 0;
}

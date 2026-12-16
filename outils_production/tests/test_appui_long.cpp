// Remise a zero au bouton : la logique jouee sur le Mac, milliseconde par milliseconde.
//   c++ -std=c++17 -o /tmp/t outils_production/tests/test_appui_long.cpp && /tmp/t
#include "../../adhanbox_v3/appui_long.h"
#include <cstdio>
#include <string>
#include <vector>

struct Appui { uint32_t de, a; };
struct Son { uint32_t de, a; };

// Rejoue des appuis (et des sons) et rend ce qui s'est passe, ex. "V10000 E15000".
// depart : valeur de millis() au debut ; gel : loop() retenue entre ces deux instants.
static std::string jouer(std::vector<Appui> ap, std::vector<Son> sons = {}, uint32_t depart = 1000,
                         Son gel = {0, 0}, uint32_t fin = 60000) {
  AppuiLong al;
  uint32_t deb[4] = {}, dur[4] = {}, n = 0, t0 = 0;
  bool tenu = false;
  std::string r;
  for (uint32_t t = 0; t < fin; t++) {
    bool b = false, son = false;
    for (auto &x : ap) if (t >= x.de && t < x.a) b = true;
    for (auto &x : sons) if (t >= x.de && t < x.a) son = true;
    if (b && !tenu) { t0 = depart + t; tenu = true; }
    if (!b && tenu) { deb[n & 3] = t0; dur[n & 3] = depart + t - t0; n++; tenu = false; }
    if (t % 7 || (t >= gel.de && t < gel.a)) continue;       // un tour de loop() toutes les 7 ms
    auto a = al.tick(depart + t, son, tenu, t0, n, deb, dur);
    const char *nom = a == AppuiLong::ALLUMER ? "V" : a == AppuiLong::ETEINDRE ? "-" : a == AppuiLong::EFFACER ? "EFFACE" : nullptr;
    if (nom) { r += (r.empty() ? "" : " ") + std::string(nom); if (a == AppuiLong::EFFACER) return r; }
  }
  return r;
}

static int ko = 0;
static void attendu(const char *quoi, const std::string &vu, const std::string &voulu) {
  const bool ok = vu == voulu;
  if (!ok) ko++;
  printf("%s  %-62s %s\n", ok ? "ok " : "KO ", quoi, ok ? "" : ("vu « " + vu + " », voulu « " + voulu + " »").c_str());
}

int main() {
  attendu("appui court", jouer({{100, 300}}), "");
  attendu("maintien de 9,9 s", jouer({{100, 10000}}), "");
  attendu("10 s puis rien : le vert s'eteint", jouer({{100, 11000}}), "V -");
  attendu("10 s puis un appui dans les 5 s : efface", jouer({{100, 11000}, {12000, 12300}}), "V EFFACE");
  attendu("l'appui de confirmation arrive a 4,9 s", jouer({{0, 10500}, {14900, 15200}}), "V EFFACE");
  attendu("l'appui de confirmation arrive trop tard", jouer({{0, 10500}, {15300, 15600}}), "V -");
  attendu("doigt jamais relache (bouton coince) : un seul vert", jouer({{100, 59000}}), "V -");
  attendu("relache apres le vert puis appui", jouer({{0, 16000}, {17000, 17300}}), "V -");
  attendu("rebond juste apres le relache (200 ms)", jouer({{0, 11000}, {11200, 11400}}), "V -");
  attendu("parasite de 40 ms pendant le vert", jouer({{0, 11000}, {12000, 12040}}), "V -");
  attendu("maintien pendant l'adhan", jouer({{5000, 30000}}, {{0, 40000}}), "");
  attendu("maintien qui a arrete le son", jouer({{5000, 30000}}, {{0, 5100}}), "");
  attendu("l'adhan part pendant le maintien", jouer({{0, 30000}}, {{6000, 20000}}), "");
  attendu("l'adhan part pendant le vert, puis appui pour l'arreter", jouer({{0, 11000}, {13000, 13300}}, {{12000, 13100}}), "V -");
  attendu("trois appuis courts", jouer({{0, 200}, {600, 800}, {1200, 1400}}), "");
  attendu("deux maintiens de suite sans confirmer", jouer({{0, 10500}, {20000, 30500}}), "V - V -");
  attendu("loop() retenue pendant la confirmation", jouer({{0, 11000}, {12000, 12300}}, {}, 1000, {11900, 16500}), "V EFFACE");
  attendu("loop() retenue pendant la fin du maintien : pas de vert", jouer({{0, 10500}}, {}, 1000, {9000, 12000}), "");
  attendu("millis() repasse a zero (49 jours) en plein geste", jouer({{0, 11000}, {12000, 12300}}, {}, 0xFFFFFFFFu - 8000), "V EFFACE");
  printf(ko ? "\n%d ECHEC(S)\n" : "\nTout passe.\n", ko);
  return ko ? 1 : 0;
}

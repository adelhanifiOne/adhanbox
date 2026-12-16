// [REMISE A ZERO AU BOUTON] Dix secondes d'appui, clignotement rouge/vert cinq
// secondes (« le vert » ci-dessous), un nouvel appui pendant ce temps = tout effacer. Demande d'Adel, 16/12/2026.
//
// Aucune dependance Arduino ici : outils_production/tests/test_appui_long.cpp
// fait tourner cette logique sur le Mac.
//
// RESERVE AU POUSSOIR MECANIQUE (voir boutonEstPoussoir() dans le .ino). Le
// capteur tactile TTP223 reste « appuye » tant que le son dure, sans personne
// devant : sur ces boites, un adhan suffirait a faire le geste tout seul.
#pragma once
#include <stdint.h>

#define RAZ_TENUE_MS   10000u   // maintien qui allume le vert
#define RAZ_VERT_MS     5000u   // temps laisse pour confirmer
#define RAZ_ECART_MS     300u   // entre le relache et la confirmation : un doigt qui tremble ne compte pas
#define RAZ_CONFIRME_MS   80u   // duree minimale de l'appui de confirmation

class AppuiLong {
 public:
  enum Action { RIEN, ALLUMER, ETEINDRE, EFFACER };

  bool vert() const { return _vert; }

  // son        : une lecture est en cours
  // tenu, t0   : appui en cours et son debut
  // n          : nombre d'appuis termines ; debut[]/duree[] : anneau des 4 derniers
  Action tick(uint32_t now, bool son, bool tenu, uint32_t t0, uint32_t n,
              const volatile uint32_t *debut, const volatile uint32_t *duree) {
    // Un son joue : ce bouton sert a l'arreter, jamais a effacer. L'appui en
    // cours est ecarte jusqu'au relache, meme si le son s'arrete entre-temps.
    if (son) {
      if (tenu) { _refuse = t0; _aRefuse = true; }
      _vus = n;
      if (_vert) { _vert = false; return ETEINDRE; }
      return RIEN;
    }
    if (!_vert) {
      _vus = n;
      if (!tenu || (_aRefuse && t0 == _refuse)) return RIEN;
      if (now - t0 < RAZ_TENUE_MS) return RIEN;
      _refuse = t0; _aRefuse = true;      // un maintien = un seul vert
      _long = t0; _relache = false;
      _vert = true; _vertDe = now;
      return ALLUMER;
    }
    // Vert : on relit d'abord les appuis termines, loop() a pu etre retenue.
    while (_vus != n) {
      const uint32_t d = debut[_vus & 3], l = duree[_vus & 3];
      _vus++;
      if (d == _long) { _relache = true; _fin = d + l; continue; }
      if (confirme(d) && l >= RAZ_CONFIRME_MS) { _vert = false; return EFFACER; }
    }
    if (tenu && t0 != _long && confirme(t0) && now - t0 >= RAZ_CONFIRME_MS) {
      _vert = false;
      return EFFACER;
    }
    if (now - _vertDe >= RAZ_VERT_MS) {
      // Un appui commence a la derniere seconde a encore le droit de finir.
      if (tenu && t0 != _long && confirme(t0)) return RIEN;
      if (tenu) { _refuse = t0; _aRefuse = true; }
      _vert = false;
      return ETEINDRE;
    }
    return RIEN;
  }

 private:
  bool confirme(uint32_t d) const {
    return _relache && d - _vertDe < RAZ_VERT_MS && d - _fin >= RAZ_ECART_MS && d - _fin < RAZ_VERT_MS;
  }
  bool _vert = false, _aRefuse = false, _relache = false;
  uint32_t _vertDe = 0, _refuse = 0, _long = 0, _fin = 0, _vus = 0;
};

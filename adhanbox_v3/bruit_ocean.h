// ── [BRUIT BLANC] Bruit d'ocean calcule par la carte ─────────────────────────
// Pour endormir un bebe : un souffle continu (le fond de l'eau) sur lequel des
// vagues montent et retombent toutes les 9 a 15 s. Rien n'est lu sur la carte SD
// ni sur Internet : le son est FABRIQUE echantillon par echantillon. Il n'a donc
// ni fin ni raccord audible, il tourne toute une nuit sans user la carte SD, et
// il marche Wi-Fi coupe.
//
// OceanSynth ne depend pas d'Arduino : le meme code se compile sur le Mac pour
// ecouter et mesurer le son avant de le mettre dans une box.
#pragma once
#include <math.h>
#include <stdint.h>

class OceanSynth {
  static constexpr float FS = 44100.0f;
  static const int BLOC = 64;             // les reglages lents sont revus tous les 64 echantillons
  struct Vague {
    float p = 0, pas = 0, amp = 1;        // avancement 0..1, vitesse, force de CETTE vague
    float env = 0, coef = 0.05f, a = 0, b = 0;   // hauteur, ouverture du filtre, etats
    float mousse = 0;                     // le chuintement qui suit la crete
  };
  uint32_t _g;
  float _b0 = 0, _b1 = 0, _b2 = 0;        // bruit rose (Kellet, version courte)
  float _lit = 0, _lit2 = 0;              // le fond : souffle grave et continu
  float _mLp = 0, _mLp2 = 0;              // la mousse : bruit clair, adouci
  float _hx = 0, _hy = 0, _hx2 = 0, _hy2 = 0;   // passe-haut
  float _fondu = 0, _fonduPas = 0;        // montee et descente du volume
  Vague _v[2];
  int _n = 0;

  inline float bruit() {                  // -1..1
    _g ^= _g << 13; _g ^= _g >> 17; _g ^= _g << 5;
    return (float)(int32_t)_g * 4.6566129e-10f;
  }
  static inline float doux(float x) { return x * x * (3.0f - 2.0f * x); }

  void nouvelle(Vague &v) {
    const float duree = 12.0f + 3.0f * bruit();               // 9 a 15 s
    v.pas = (float)BLOC / (FS * duree);
    v.amp = 0.86f + 0.14f * bruit();                          // 0,72 a 1
  }
  void reglages() {
    for (Vague &v : _v) {
      v.p += v.pas;
      if (v.p >= 1.0f) { v.p -= 1.0f; nouvelle(v); }
      const float crete = 0.42f;          // la vague monte moins longtemps qu'elle ne se retire
      const float e = v.p < crete ? doux(v.p / crete) : doux((1.0f - v.p) / (1.0f - crete));
      v.env = e * v.amp;
      // plus la vague est haute, plus elle est claire : c'est ce qui la fait « arriver »
      const float fc = 360.0f + 1500.0f * v.env * v.env;
      const float w = 6.2831853f * fc / FS;
      v.coef = w / (1.0f + w);
      const float x = (v.p - 0.36f) / 0.50f;
      v.mousse = (x <= 0.0f || x >= 1.0f) ? 0.0f
               : (x < 0.30f ? doux(x / 0.30f) : doux((1.0f - x) / 0.70f)) * v.amp;
    }
  }

 public:
  explicit OceanSynth(uint32_t graine = 0x1F2E3D4Cu) : _g(graine ? graine : 1u) {
    for (Vague &v : _v) nouvelle(v);
    _v[1].p = 0.5f;                       // deux vagues decalees : jamais de silence entre elles
    _fonduPas = 1.0f / (FS * 4.0f);       // 4 s pour monter : un bebe ne sursaute pas
    reglages();
  }
  void eteindre() { _fonduPas = -1.0f / (FS * 0.8f); }        // 0,8 s pour descendre
  bool eteint() const { return _fonduPas < 0 && _fondu <= 0; }

  int16_t suivant() {
    if (++_n >= BLOC) { _n = 0; reglages(); }
    const float w = bruit();
    _b0 = 0.99765f * _b0 + w * 0.0990460f;
    _b1 = 0.96300f * _b1 + w * 0.2965164f;
    _b2 = 0.57000f * _b2 + w * 1.0526913f;
    const float rose = (_b0 + _b1 + _b2 + w * 0.1848f) * 0.25f;
    _lit += 0.075f * (rose - _lit);       // ~540 Hz
    _lit2 += 0.20f * (_lit - _lit2);
    float y = 0.75f * _lit2;
    for (Vague &v : _v) {
      const float x = bruit();
      v.a += v.coef * (x - v.a);
      v.b += v.coef * (v.a - v.b);
      y += 1.75f * v.env * v.b;
    }
    // mousse : bruit entre ~1,5 et ~5 kHz, tres discret
    _mLp += 0.50f * (w - _mLp);
    _mLp2 += 0.19f * (_mLp - _mLp2);
    y += 0.085f * (_v[0].mousse + _v[1].mousse) * (_mLp - _mLp2);
    // deux passe-haut a ~170 Hz : en dessous, le petit haut-parleur ne fait que bouger
    _hy = 0.9764f * (_hy + y - _hx); _hx = y;
    _hy2 = 0.9764f * (_hy2 + _hy - _hx2); _hx2 = _hy;
    _fondu += _fonduPas;
    if (_fondu > 1.0f) _fondu = 1.0f; else if (_fondu < 0.0f) _fondu = 0.0f;
    float s = _hy2 * _fondu * _fondu * GAIN;
    if (s > 30000.0f) s = 30000.0f; else if (s < -30000.0f) s = -30000.0f;
    return (int16_t)s;
  }
  static constexpr float GAIN = 29000.0f;
};

#ifdef ARDUINO
#include <AudioGenerator.h>
// Le meme son, presente comme un « decodeur » : la pompe audio l'alimente comme
// un MP3, sans source.
class AudioGeneratorOcean : public AudioGenerator {
  OceanSynth _o;
  bool _pret = false;
 public:
  AudioGeneratorOcean() : _o(esp_random()) { running = false; file = nullptr; output = nullptr; }
  bool begin(AudioFileSource *, AudioOutput *sortie) override {
    output = sortie;
    output->SetRate(44100);               // avant begin() : l'horloge est reglee une seule fois
    output->SetChannels(2);
    if (!output->begin()) return false;
    running = true;
    return true;
  }
  bool loop() override {
    if (!running) return false;
    for (int i = 0; i < 4096; i++) {      // borne : on rend toujours la main
      if (!_pret) { lastSample[0] = lastSample[1] = _o.suivant(); _pret = true; }
      if (!output->ConsumeSample(lastSample)) break;
      _pret = false;
    }
    output->loop();
    return true;
  }
  bool stop() override { if (!running) return false; running = false; return output->stop(); }
  bool isRunning() override { return running; }
  void eteindre() { _o.eteindre(); }
  bool eteint() const { return _o.eteint(); }
};
#endif

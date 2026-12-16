// AdhanBox - minimal sketch adding AP configuration via smartphone geolocation
// - Starts an AP when a long-press is detected on CONFIG_BUTTON_PIN
// - Serves a small webpage that requests navigator.geolocation and POSTs lat/lon
// - Stores lat/lon/accuracy/timestamp in Preferences (NVS)
//Version: 3.0.63 (AdhanBox V3 / HW v3)
#include <Arduino.h>
#include <esp_mac.h>   // esp_read_mac() : MAC eFuse, lisible sans Wi-Fi
#include <Wire.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

// ── [TLS] Verifier a qui on parle ───────────────────────────────────────────
// Jusqu'ici les trois connexions chiffrees de la carte appelaient setInsecure() :
// elles etablissaient bien un canal chiffre, mais SANS verifier le certificat du
// serveur d'en face. Sur un Wi-Fi hostile ou avec un DNS detourne, n'importe qui
// pouvait se faire passer pour mawaqit.net et envoyer de faux horaires de priere
// - une famille aurait prie a la mauvaise heure sans jamais rien remarquer - ou
// se faire passer pour GitHub et remplacer les fichiers audio telecharges.
//
// On s'appuie sur le magasin de certificats racine fourni par l'ESP-IDF, deja
// present dans les bibliotheques. On ne fige PAS un certificat particulier :
// les autorites renouvellent les leurs, et un certificat epingle transformerait
// chaque rotation en panne generale du parc, sans moyen de la voir venir.
extern const uint8_t x509_crt_bundle_start[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t x509_crt_bundle_end[]   asm("_binary_x509_crt_bundle_end");

static inline void securiser(WiFiClientSecure &c) {
  c.setCACertBundle(x509_crt_bundle_start,
                    (size_t)(x509_crt_bundle_end - x509_crt_bundle_start));
}
#include <WebServer.h>
#include <Preferences.h>
#include <nvs_flash.h>   // [BANC] remise a zero usine : effacement de la NVS
#include <esp_wifi.h>    // [BANC] lecture des identifiants Wi-Fi memorises
#include <esp_heap_caps.h>   // [CREPITEMENT] taille du coussin DMA selon la memoire libre
#include <nvs.h>             // [JOURNAL 3.0.60] nvs_get_stats
#include <esp_system.h>      // [CREPITEMENT] esp_reset_reason : pourquoi la carte a redemarre
#include <esp_timer.h>       // [CREPITEMENT] sonde CPU du banc (IRAM)
#include <RTClib.h>
#include "rx8025t.h"   // [V3] RTC Epson RX-8025T (remplace le DS3231)
#include <SPI.h>
#include <SD.h>
#include <AudioOutputI2S.h>
#include <AudioGeneratorMP3.h>
#include <AudioGeneratorWAV.h>
#include <AudioFileSourceSD.h>
#include <AudioFileSourceBuffer.h>
#include "appui_long.h"    // [RAZ] remise a zero au bouton
#include "bruit_ocean.h"   // [BRUIT BLANC] bruit d'ocean calcule par la carte
#include <Adafruit_NeoPixel.h>
// ESP32 LEDC helpers (provides ledcSetup, ledcAttachPin, ledcWrite)
#include <esp32-hal-ledc.h>
// DNS server for captive portal behavior
#include <DNSServer.h>
// mDNS support for discovery via adhanbox.local
#include <ESPmDNS.h>
// OTA firmware updates
#include <ArduinoOTA.h>
#include <Update.h>
// Ensure low-level LEDC declarations are available on all toolchains
#include <driver/ledc.h>
#include <driver/gpio.h>

// LEDC prototypes are provided by <esp32-hal-ledc.h> from the ESP32 core.

#include <soc/gpio_struct.h>
#include <HTTPClient.h>
#include <PubSubClient.h>
#include <time.h>
#include <esp_sntp.h>       // [HEURE] savoir si NTP a VRAIMENT repondu
#include <math.h>
#include "esp_task_wdt.h"   // [SECU] watchdog materiel : reboot si le firmware freeze
#include "esp_ota_ops.h"    // [SECU] rollback OTA : revient a la version precedente si le firmware boot-loop
#include "mbedtls/sha256.h"  // [DIRECT] mot de passe du Wi-Fi de la box, tire du jeton

// [MESURE] Firmware de mesure du tactile integre de l'ESP32 (jamais publie) :
// compiler avec -DMESURE_TACTILE=1. A 0, rien de ce qui le concerne n'est compile.
#ifndef MESURE_TACTILE
#define MESURE_TACTILE 0
#endif
#if MESURE_TACTILE
#include "driver/touch_sens.h"
#endif
static volatile bool _wdtArmed = false;  // WDT arme seulement une fois loop() lance
// BLE provisioning (first-boot WiFi setup without leaving the app)
#define ENABLE_BLE 1

#if ENABLE_BLE
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>

// ── BLE Provisioning ─────────────────────────────────────────────────────────
// Custom GATT service for WiFi credential exchange
#define BLE_SVC_UUID       "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define BLE_SSID_UUID      "beb5483e-36e1-4688-b7f5-ea07361b26a8"    // write
#define BLE_PASS_UUID      "beb5483e-36e1-4688-b7f5-ea07361b26a9"    // write
#define BLE_STATUS_UUID    "beb5483e-36e1-4688-b7f5-ea07361b26aa"   // read+notify
#define BLE_WIFI_SCAN_UUID "beb5483e-36e1-4688-b7f5-ea07361b26ab"   // write+notify (wifi scan)

static BLEServer *_bleServer = nullptr;
static BLECharacteristic *_bleStatusChar = nullptr;
static BLECharacteristic *_bleWifiScanChar = nullptr;  // WiFi scan results
static bool _bleActive = false;
static bool _bleClientConn = false;
static String _blePendingSSID;
static String _blePendingPass;
static volatile bool _bleCredsReady = false;  // set in BLE task, handled in loop()
// [3.0.51] Vrai quand le BLE tourne en ARRIERE-PLAN : box deja configuree,
// demarree sans reseau. La boucle garde la main (adhan, lumiere, bouton) ; voir
// setup() et libererBlePourLeSon().
static bool _bleFond = false;

class _BLEServerCB : public BLEServerCallbacks {
  void onConnect(BLEServer *) override {
    _bleClientConn = true;
    Serial.println("[BLE] client connected");
  }
  void onDisconnect(BLEServer *s) override {
    _bleClientConn = false;
    Serial.println("[BLE] client disconnected");
    if (_bleActive) s->startAdvertising();  // keep advertising for retry
  }
};

class _BLESsidCB : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    _blePendingSSID = c->getValue().c_str();
    Serial.printf("[BLE] SSID: %s\n", _blePendingSSID.c_str());
  }
};

class _BLEPassCB : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    _blePendingPass = c->getValue().c_str();
    Serial.println("[BLE] password received");
    if (_blePendingSSID.length() > 0) _bleCredsReady = true;
  }
};

// ── BLE WiFi Scan callback ─────────────────────────────────────────────────────
// When the app writes "scan" to this characteristic, the ESP32 scans nearby
// WiFi networks and notifies the result as JSON (max 20 networks, sorted by RSSI).
class _BLEWifiScanCB : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    String cmd = String(c->getValue().c_str());
    cmd.trim();
    if (cmd != "scan") return;

    Serial.println("[BLE] WiFi scan requested by client");

    // Run scan in a FreeRTOS task to avoid blocking BLE stack
    xTaskCreate([](void*) {
      // Switch to STA mode temporarily for scan (doesn't disconnect if already STA)
      WiFi.mode(WIFI_STA);
      // Nettoyer l'etat WiFi : au boot, setAutoReconnect(true) relance des tentatives
      // de connexion en arriere-plan -> scanNetworks() renvoie -2 (WIFI_SCAN_RUNNING)
      // et 0 reseau. On coupe la reconnexion auto + on purge un scan reste coince.
      WiFi.setAutoReconnect(false);
      WiFi.disconnect(false, false);  // stoppe la tentative en cours, garde les creds
      delay(200);
      WiFi.scanDelete();
      int n = WiFi.scanNetworks(false, true);  // async=false, show_hidden=true
      // Retour negatif (-2 running / -1 failed) -> on reessaie proprement.
      for (int attempt = 0; n < 0 && attempt < 4; attempt++) {
        Serial.printf("[BLE] WiFi scan retour %d, nouvelle tentative %d/4...\n", n, attempt + 1);
        WiFi.scanDelete();
        delay(400);
        n = WiFi.scanNetworks(false, true);
      }
      if (n < 0) n = 0;
      WiFi.setAutoReconnect(true);  // restaurer le comportement normal
      Serial.printf("[BLE] WiFi scan found %d networks\n", n);

      int count = min(n, 20);
      if (_bleWifiScanChar && _bleClientConn) {
        // Send start packet
        String startJson = "{\"type\":\"start\",\"count\":" + String(count) + "}";
        _bleWifiScanChar->setValue(startJson.c_str());
        _bleWifiScanChar->notify();
        delay(40);

        for (int i = 0; i < count; i++) {
          if (!_bleClientConn) break;
          String ssid = WiFi.SSID(i);
          ssid.replace("\\", "\\\\");
          ssid.replace("\"", "\\\"");

          String itemJson = "{\"type\":\"item\",\"ssid\":\"" + ssid + "\",\"rssi\":" + String(WiFi.RSSI(i)) + ",\"secure\":" + String(WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? 0 : 1) + "}";
          _bleWifiScanChar->setValue(itemJson.c_str());
          _bleWifiScanChar->notify();
          delay(40);
        }

        if (_bleClientConn) {
          String endJson = "{\"type\":\"end\"}";
          _bleWifiScanChar->setValue(endJson.c_str());
          _bleWifiScanChar->notify();
        }
        Serial.printf("[BLE] Streamed %d WiFi networks via BLE notifications\n", count);
      }
      WiFi.scanDelete();
      vTaskDelete(nullptr);
    }, "ble_wifi_scan", 16384, nullptr, 1, nullptr);
  }
};
#else
static bool _bleActive = false;
static bool _bleFond = false;
#endif
// ─────────────────────────────────────────────────────────────────────────────

// ── MQTT ─────────────────────────────────────────────────────────────────────
WiFiClient mqttWifiClient;
PubSubClient mqtt(mqttWifiClient);

#define MQTT_PORT 1883
// L'identifiant de client doit etre UNIQUE sur un broker : deux clients qui
// portent le meme nom s'ejectent mutuellement, en boucle. Sur un broker public
// comme celui de la demonstration en mosquee, « adhanbox » tout court suffisait
// a ce que n'importe qui mette la boite hors ligne en se connectant sous le
// meme nom. On y accroche donc l'identifiant de la carte. Voir topicPour().
#define MQTT_CLIENT_ID_BASE "adhanbox"
#define MQTT_RECONNECT_MS 5000UL

// Subscribe topics
// [MOSQUEE] Les sujets etaient FIXES : deux AdhanBox branchees au meme broker
// auraient obei aux memes ordres, et n'importe qui connaissant le nom pouvait
// les envoyer. Ils sont desormais prefixes par l'identifiant unique de la
// carte, qui n'est ni devinable ni partage : adhanbox/<device_id>/...
// Les constantes ci-dessous restent les suffixes.
#define TOPIC_ADHAN_TRIGGER "adhanbox/adhan/trigger"
#define TOPIC_AUDIO_PLAY "adhanbox/audio/play"
#define TOPIC_AUDIO_STOP "adhanbox/audio/stop"
#define TOPIC_AUDIO_VOLUME "adhanbox/audio/volume"
#define TOPIC_LED_SCENARIO "adhanbox/led/scenario"
#define TOPIC_LED_BRIGHTNESS "adhanbox/led/brightness"

// Publish topics
// [MOSQUEE] Presence. La page ne peut pas deviner si la boite est au bout : elle
// ne voit que SA propre liaison au serveur. Sans ce sujet, une boite debranchee
// laissait la page afficher « Prete » et un fidele appuyait dans le vide.
// Le message « absente » est confie au serveur comme testament : il le publie
// lui-meme si la boite disparait sans prevenir - coupure de courant comprise.
#define TOPIC_PRESENCE "adhanbox/presence"
#define TOPIC_STATUS "adhanbox/status"
#define TOPIC_AUDIO_STATUS "adhanbox/audio/status"
#define TOPIC_PRAYER_FIRED "adhanbox/prayer/fired"

// ── [MOSQUEE] Mode demonstration ───────────────────────────────────────────
// Pose une AdhanBox dans une mosquee et laisse les fideles la piloter depuis
// leur telephone. Trois garde-fous, sans lesquels l'imam fait retirer la boite
// le premier jour :
//   - un PLAFOND de volume, applique dans le firmware et pas seulement dans la
//     page : c'est le seul endroit ou personne ne peut le contourner ;
//   - un DELAI entre deux declenchements, pour qu'un groupe d'adolescents ne
//     puisse pas enchainer les adhans ;
//   - un SILENCE autour des heures de priere, de quelques minutes avant
//     l'appel a la fin de l'office.
// Hors mode demonstration, rien de tout cela ne s'applique : une boite chez un
// client garde son comportement habituel.
bool     demoActif       = false;
int      demoVolumeMax   = 15;    // sur 30, soit 50 % de la puissance
uint32_t demoDelaiS      = 0;     // repos apres la FIN d une lecture ; 0 = aucun,
                                  // on peut couper et relancer quand on veut
uint16_t demoAvantPriere = 0;     // minutes de silence avant l'appel ; 0 = aucun
uint16_t demoApresPriere = 0;     // minutes de silence apres ; 0 = aucun
uint32_t demoPriereA   = 0;       // unixtime du dernier adhan de priere reellement joue
unsigned long demoFin  = 0;       // millis() de la fin de la derniere lecture
String   demoRefus;               // pourquoi le dernier ordre a ete refuse

// ─────────────────────────────────────────────────────────────────────────────

// ── OTA ──────────────────────────────────────────────────────────────────────
#define OTA_HOSTNAME "adhanbox"
// OTA password and API token are generated randomly at first boot and stored in NVS.
// Never hardcoded — unique per device.
static String _otaPass;   // loaded/generated in setup()
static String _apiToken;  // loaded/generated in setup()

// ── Async WiFi connect state machine ─────────────────────────────────────────
// handleConnectWifi() stores the request here and returns 202 immediately.
// loop() drives the actual connection and updates wifiConnectState.
enum WifiConnectState { WCS_IDLE,
                        WCS_CONNECTING,
                        WCS_CONNECTED,
                        WCS_FAILED };
static WifiConnectState wifiConnectState = WCS_IDLE;
static String wifiConnectSSID;
static String wifiConnectPass;
static unsigned long wifiConnectStart = 0;
#define WIFI_CONNECT_TIMEOUT_MS 20000UL

// Addressable LED configuration
#ifndef LED_NUM
#define LED_NUM 25  // change to the number of LEDs on your strip
#endif
const uint8_t LED_START_INDEX = 0;  // start from first pixel (all LEDs enabled)
// Data pin for addressable strip (default user wiring)
#ifndef LED_DATA_PIN
#define LED_DATA_PIN 8
#endif
// If you later want a PWM fallback (non-addressable), set to false.
bool useAddressableLEDs = true;
// Adafruit_NeoPixel: NEO_GRB = WS2812B with G,R,B byte order
Adafruit_NeoPixel leds(LED_NUM, LED_DATA_PIN, NEO_GRB + NEO_KHZ800);
// Button to start config AP (long press)
#ifndef CONFIG_BUTTON_PIN
// Default config button pin: GPIO11 is often used by flash/SPI on ESP32
// and can behave unpredictably. Use a safe GPIO (for example GPIO4).
// Change this if your button is wired to a different pin.
#define CONFIG_BUTTON_PIN 6  // change according to your wiring
#endif

#define AP_SSID_PREFIX "AdhanBox-"
#define AP_TIMEOUT_MS (5 * 60 * 1000UL)  // AP auto-stop after 5 minutes

WebServer server(80);
Preferences prefs;
bool apRunning = false;
unsigned long apStartTime = 0;
// DNS server instance for captive portal redirection
DNSServer dnsServer;
const byte DNS_PORT = 53;

RX8025T rtc;   // [V3] DTCXO integre, I2C 0x32, /INT -> GPIO7
bool rtcPresent = false;
// ===== AdhanBox V2 : moteur audio I2S + microSD =====
#define I2S_DIN_PIN   1
#define I2S_LRC_PIN   2
#define I2S_BCLK_PIN  3
#define SD_CS_PIN     10
#define SD_MOSI_PIN   11
#define SD_SCK_PIN    12
#define SD_MISO_PIN   13

// ── [CREPITEMENT] Mesure du blocage de loop() PENDANT la lecture ───────────
// Le diagnostic SD mesure a l'ARRET : il ne peut pas voir ce defaut-ci. Or le
// DMA I2S fait 16 Ko, soit ~90 ms de son : si une iteration de loop() dure plus
// longtemps que ca, le peripherique n'a plus rien a jouer et on entend un clic.
// On mesure donc l'ecart entre deux tours de boucle pendant que ca joue, et le
// temps passe dans les trois appels susceptibles de bloquer :
//   pump  = decodage + lecture SD. AudioFileSourceBuffer::fill() appelle
//           readNonBlock(), qui n'a AUCUNE implementation non bloquante pour la
//           SD (AudioFileSource.h : readNonBlock -> read). Il peut donc demander
//           jusqu'a 32 Ko d'un coup, soit ~278 ms a 1 MHz. Premier suspect.
//   tick  = azkar/coran + synchro de contenu.
//   http  = server.handleClient().
// Lecture : si ecart_max reste petit (< 20 ms) alors que ca crepite, la boucle
// n'y est pour rien et il faut chercher cote materiel.
// ── [PLANTAGE] Miette de pain : ce que la carte faisait juste avant ─────────
// RTC_NOINIT_ATTR : le demarrage NE remet PAS cette memoire a zero, elle
// survit donc a un plantage et a son redemarrage (meme mecanique que
// g_pairBootMagic). Un boitier ferme chez un client ne peut pas etre branche
// en USB : sans ca, il oublie son plantage en redemarrant, et on ne saura
// jamais ou il est mort. Avec ca, le diagnostic le dit.
#define MIETTE_MAGIC 0xADB1E7E5u
RTC_NOINIT_ATTR uint32_t g_mietteMagic;
RTC_NOINIT_ATTR char     g_miette[40];
RTC_NOINIT_ATTR uint32_t g_mietteInfo;
static char     g_mietteAvant[40] = {0};   // relue au demarrage, pour le diag
static uint32_t g_mietteAvantInfo = 0;

static void miette(const char *quoi, uint32_t info = 0) {
  g_mietteMagic = MIETTE_MAGIC;
  strncpy(g_miette, quoi, sizeof(g_miette) - 1);
  g_miette[sizeof(g_miette) - 1] = 0;
  g_mietteInfo = info;
}

// [CORAN] Vrai pendant le passage d'une sourate a la suivante. L'application
// sonde /api/audio/status toutes les 2,5 s et avance elle aussi la file des
// qu'elle voit la lecture s'arreter (playback_provider.dart, autoplay). Sans ce
// drapeau, le trou de ~400 ms entre deux sourates serait vu une fois sur cinq :
// les deux enchainements partiraient ensemble et la sourate repartirait du
// debut. Tant qu'il est leve, la box se declare « en lecture ».
volatile bool g_enchainement = false;

// [RATTRAPAGE 3.0.59] Vrai quand une lecture a ete refusee faute de RAM DMA
// pour ouvrir le canal audio (voir I2SAudio::lancer). Le 21/10/2026 a Fajr, la
// box d'Adel a ouvert le canal avec 1 176 octets libres : assert, PANIQUE,
// redemarrage, adhan perdu. Desormais on ne l'ouvre pas : l'adhan redemarre la
// carte proprement et rattraperAdhanInterrompu() le rejoue, RAM neuve.
bool g_ramAudioManque = false;

// ── [SYNCHRO] Etat partage entre la tache de synchro, loop() et playPath ────
volatile bool _syncRunning  = false;    // la tache de synchro tourne
volatile bool _syncAbandon  = false;    // playPath lui demande de tout lacher
volatile bool _sdTestRunning = false;   // [SD TEST] le banc d'ecriture de la carte tourne (3.0.54)
bool          _syncAFaire   = true;     // une synchro est due (boot, ou reprise)
unsigned long _syncPasAvant = 0;        // millis() avant lequel on ne relance pas

// ── [COUPURE] Qui a arrete la derniere lecture, et quand ────────────────────
// « L'adhan coupe peu apres le debut » peut venir du bouton tactile (une
// nappe de haut-parleur qui passe pres du capteur le declenche au son : observe
// au montage), de l'application, de la fin du fichier, du decodeur qui renonce
// (lectures SD a zero octet), ou d'une nouvelle lecture qui prend la place
// (azkar programmes juste apres l'adhan). Meme symptome, cinq causes : on note
// laquelle, avec le fichier, le temps ecoule et la position dans le fichier.
struct Coupure {
  char     cause[40];
  char     fichier[32];
  uint32_t apresMs;       // temps entre le debut de la lecture et l'arret
  uint8_t  positionPct;   // ou en etait le fichier (0-100)
  uint32_t boutonMs;      // pour le bouton : duree totale de l'appui
};
Coupure g_coupure = {"-", "-", 0, 0, 0};
static void noterCoupure(const char *cause, const char *fichier, uint32_t debutMs, uint32_t pos, uint32_t taille) {
  strncpy(g_coupure.cause, cause, sizeof(g_coupure.cause) - 1); g_coupure.cause[sizeof(g_coupure.cause) - 1] = 0;
  strncpy(g_coupure.fichier, (fichier && fichier[0]) ? fichier : "-", sizeof(g_coupure.fichier) - 1);
  g_coupure.fichier[sizeof(g_coupure.fichier) - 1] = 0;
  g_coupure.apresMs = debutMs ? (millis() - debutMs) : 0;
  g_coupure.positionPct = taille ? (uint8_t)((uint64_t)pos * 100 / taille) : 0;
  g_coupure.boutonMs = 0;
  Serial.printf("[Audio] coupure : %s, %s apres %lu ms (%u %%)\n", g_coupure.cause, g_coupure.fichier,
                (unsigned long)g_coupure.apresMs, g_coupure.positionPct);
}

struct BlocageAudio {
  // Tout est mesure PENDANT la lecture, et seulement passe les 3 premieres
  // secondes : le demarrage (900 ms de silence de calage + remplissage initial
  // de 32 Ko) bloque la boucle 1,3 a 1,6 s de facon normale et silencieuse, et
  // polluait tous les maxima (mesure du 07/09 : http 1635 ms = la requete de
  // lecture elle-meme, pump 388 ms = le remplissage initial).
  uint32_t debutMs;                    // millis() au playPath
  uint32_t dmaLibre;                   // RAM DMA interne libre au moment de choisir le coussin
  uint32_t dmaMs;                      // taille du coussin DMA, en ms de son
  uint32_t tours, ecartMaxUs, pumpMaxUs, tickMaxUs, httpMaxUs;
  uint32_t n50_90, n90_200, n200_500, n500;   // repartition des tours lents
  uint32_t supDma;                     // tours plus longs que le coussin = clics
  char httpUri[48];                    // la requete qui a produit httpMaxUs
  char uriEnCours[48];                 // posee par requireApiKey() pendant le traitement
  void raz() {
    tours = ecartMaxUs = pumpMaxUs = tickMaxUs = httpMaxUs = 0;
    n50_90 = n90_200 = n200_500 = n500 = supDma = 0;
    httpUri[0] = 0; uriEnCours[0] = 0; debutMs = millis();
  }
  bool actif() const { return millis() - debutMs > 3000; }
  void classer(uint32_t us) {
    const uint32_t ms = us / 1000;
    if (ms >= 500) n500++; else if (ms >= 200) n200_500++;
    else if (ms >= 90) n90_200++; else if (ms >= 50) n50_90++;
    if (dmaMs && ms > dmaMs) supDma++;
  }
};
BlocageAudio g_blocage;

// ── [CREPITEMENT] Source SD a recharge BORNEE ────────────────────────────────
// AudioFileSourceBuffer::fill() recharge son tampon avec readNonBlock(), qui
// n'a aucune implementation non bloquante pour la SD : la version de base
// appelle read(), et demande tout l'espace libre du tampon, jusqu'a 32 Ko.
// A 1 MHz c'est ~278 ms de blocage d'un coup, trois fois la reserve du DMA.
// Mesure le 07/09/2026 : pump() bloque jusqu'a 534 ms pendant l'adhan.
// Ici chaque appel lit au plus PAS_RECHARGE octets. Le tampon se remplit par
// petites bouchees a chaque tour de boucle, et le debit total reste le meme :
// on ne lit pas moins, on lit plus souvent.
class AudioFileSourceSDDoux : public AudioFileSourceSD {
public:
  static const uint32_t PAS_RECHARGE = 2048;   // ~17 ms a 118 ko/s
  AudioFileSourceSDDoux(const char *chemin) : AudioFileSourceSD(chemin) {}
  uint32_t readNonBlock(void *data, uint32_t len) override {
    return AudioFileSourceSD::read(data, len > PAS_RECHARGE ? PAS_RECHARGE : len);
  }
};
static inline void _plusHaut(uint32_t &m, uint32_t v) { if (v > m) m = v; }

// [CREPITEMENT] Pourquoi la carte a demarre. « PANIQUE » = plantage logiciel :
// c'est ce que produit un assert de la bibliotheque audio quand elle n'obtient
// pas sa memoire DMA. « TENSION INSUFFISANTE » = alimentation. Le banc l'affiche.
static const char* nomRaison(esp_reset_reason_t r) {
  // ATTENTION : ce sont des valeurs d'enumeration, PAS des macros. Un
  // #ifdef ESP_RST_USB est donc toujours FAUX et supprimerait le cas au lieu de
  // le proteger — c'est ce qui laissait le banc lire « inconnu » sur une carte
  // fraichement flashee (le flashage par cable laisse ESP_RST_USB ou _JTAG).
  // La liste complete existe depuis l'IDF 5 ; le defaut rend le numero brut
  // pour qu'un cas inattendu reste identifiable au lieu de disparaitre.
  static char autre[20];
  switch (r) {
    case ESP_RST_POWERON:    return "allumage";
    case ESP_RST_EXT:        return "reset externe";
    case ESP_RST_SW:         return "logiciel";
    case ESP_RST_PANIC:      return "PANIQUE";
    case ESP_RST_INT_WDT:    return "chien de garde interruptions";
    case ESP_RST_TASK_WDT:   return "chien de garde tache";
    case ESP_RST_WDT:        return "chien de garde";
    case ESP_RST_DEEPSLEEP:  return "sortie de veille";
    case ESP_RST_BROWNOUT:   return "TENSION INSUFFISANTE";
    case ESP_RST_SDIO:       return "sdio";
    case ESP_RST_USB:        return "usb";
    case ESP_RST_JTAG:       return "jtag";
    case ESP_RST_EFUSE:      return "efuse";
    case ESP_RST_PWR_GLITCH: return "COUPURE D ALIMENTATION";
    case ESP_RST_CPU_LOCKUP: return "PROCESSEUR BLOQUE";
    default:                 snprintf(autre, sizeof(autre), "inconnu (%d)", (int)r); return autre;
  }
}
static const char* raisonRedemarrage() { return nomRaison(esp_reset_reason()); }

// [CREPITEMENT] Sonde CPU du banc. Tourne en rond pendant `us` microsecondes et
// rend de combien on a DEPASSE : si le coeur nous a ete vole entre-temps (tache
// prioritaire, ecriture flash qui gele les deux coeurs), le depassement le dit.
// En IRAM et sans acces flash pour ne dependre de rien. Sert a separer deux
// causes de gel de lecture SD qui se ressemblent : le CPU vole (logiciel) et la
// carte ou le bus SPI qui traine (materiel).
static uint32_t IRAM_ATTR tournerEnRond(uint32_t us) {
  const int64_t t0 = esp_timer_get_time();
  while (esp_timer_get_time() - t0 < (int64_t)us) { }
  return (uint32_t)(esp_timer_get_time() - t0 - us);
}

// ── [FLUX] Source audio HTTPS ────────────────────────────────────────────────
// Lire le Coran d'un recitateur qui n'est pas sur la carte SD, directement
// depuis Internet. La source HTTP de la bibliotheque ne convient pas : elle
// n'utilise qu'un client reseau NU (pas de HTTPS, donc aucun serveur moderne),
// et son calcul de fin de flux est faux (pos - size au lieu de size - pos).
// Celle-ci passe par le client securise et les certificats racines de
// securiser(), comme Mawaqit et GitHub.
// REGLE : un flux ne sert JAMAIS a l'adhan de l'heure. Seulement a l'ecoute a
// la demande ; l'adhan d'une priere reste lu depuis la SD, qui marche hors
// ligne. Une priere qui tombe pendant un flux l'arrete (playPath -> stop()).
class AudioFileSourceHTTPS : public AudioFileSource {
  // [FLUX] La source porte son propre anneau. AudioFileSourceBuffer ne
  // convient pas a un flux : sa premiere lecture recopie la source depuis le
  // debut du tampon (ce qui est deja precharge est ecrase), et un creux reseau
  // lui fait rendre 0 octet, que le decodeur MP3 prend pour la fin du fichier.
  // Vu au banc le 24/09/2026 : bascule sur la SD apres 3 s, a 1 %.
  WiFiClientSecure client;
  HTTPClient http;
  uint32_t taille = 0;             // annoncee par le serveur, 0 = inconnue
  uint32_t recu = 0;               // octets venus du reseau
  uint32_t lu = 0;                 // octets rendus au decodeur
  bool ouvert = false;
  bool fini = false;               // tout recu, ou le serveur a ferme
  uint8_t *anneau = nullptr;
  uint32_t cap = 0, tete = 0, queue = 0, niveau = 0;
  uint32_t rendre(void *data, uint32_t len) {
    const uint32_t n = len < niveau ? len : niveau;
    uint32_t fait = 0;
    while (fait < n) {
      uint32_t k = n - fait;
      if (k > cap - queue) k = cap - queue;
      memcpy((uint8_t *)data + fait, anneau + queue, k);
      queue = (queue + k) % cap;
      fait += k;
    }
    niveau -= n;
    lu += n;
    return n;
  }
 public:
  virtual ~AudioFileSourceHTTPS() override { close(); }
  void fournirAnneau(uint8_t *b, uint32_t n) { anneau = b; cap = n; tete = queue = niveau = 0; }
  uint32_t niveauTampon() const { return niveau; }
  bool termine() const { return fini; }
  // Tire du reseau ce qui est DEJA arrive, sans attendre. Borne par appel : on
  // est dans loop(), la file I2S et MQTT passent aussi par la.
  void remplir(uint32_t maxOctets = 16384) {
    if (!ouvert || fini || !anneau) return;
    auto *flux = http.getStreamPtr();
    if (!flux) { fini = true; return; }
    uint32_t pris = 0;
    while (niveau < cap && pris < maxOctets) {
      const int dispo = flux->available();
      if (dispo <= 0) { if (!flux->connected()) fini = true; break; }
      uint32_t n = (uint32_t)dispo;
      if (n > cap - niveau) n = cap - niveau;
      if (n > cap - tete) n = cap - tete;
      if (n > maxOctets - pris) n = maxOctets - pris;
      const int r = flux->read(anneau + tete, n);
      if (r <= 0) break;
      tete = (tete + (uint32_t)r) % cap;
      niveau += (uint32_t)r;
      recu += (uint32_t)r;
      pris += (uint32_t)r;
      if (taille && recu >= taille) { fini = true; break; }
    }
  }
  // Saute l'etiquette ID3v2 de tete (titre, recitateur, parfois une pochette).
  // Le decodeur y voit de faux debuts de trame, et apres trois « BUFLEN » de
  // suite la bibliotheque abandonne : vu au banc sur mp3quran, 6,8 Ko d'ID3,
  // arret a 3 s. A appeler apres la precharge, avant le decodeur.
  bool sauterId3() {
    if (niveau < 10) return true;
    uint8_t e[10];
    for (int i = 0; i < 10; i++) e[i] = anneau[(queue + i) % cap];
    if (e[0] != 'I' || e[1] != 'D' || e[2] != '3') return true;
    uint32_t n = 10 + ((uint32_t)(e[6] & 0x7f) << 21 | (uint32_t)(e[7] & 0x7f) << 14 |
                       (uint32_t)(e[8] & 0x7f) << 7 | (e[9] & 0x7f));
    if (e[5] & 0x10) n += 10;        // pied de page ID3v2.4
    Serial.printf("[FLUX] etiquette ID3 de %lu octets sautee\n", (unsigned long)n);
    const uint32_t t0 = millis();
    while (n) {
      if (niveau == 0) {
        if (fini || millis() - t0 > 6000) return false;
        remplir();
        delay(2);
        continue;
      }
      const uint32_t k = n < niveau ? n : niveau;
      queue = (queue + k) % cap;
      niveau -= k;
      lu += k;
      n -= k;
    }
    return true;
  }
  virtual bool open(const char *url) override {
    securiser(client);
    http.setReuse(false);
    http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
    http.setConnectTimeout(6000);
    http.setTimeout(8000);
    http.setUserAgent("AdhanBox/3");
    if (!http.begin(client, url)) return false;
    const int code = http.GET();
    if (code != HTTP_CODE_OK) {
      Serial.printf("[FLUX] refus HTTP %d\n", code);
      http.end();
      return false;
    }
    const int t = http.getSize();
    taille = t > 0 ? (uint32_t)t : 0;
    recu = lu = 0;
    fini = false;
    ouvert = true;
    return true;
  }
  // Tampon vide : on attend le reseau, borne. Un blanc d'une seconde vaut mieux
  // qu'une bascule, puisqu'un 0 ici arrete le decodeur. Au-dela de 2,5 s le flux
  // est tenu pour perdu et pump() passe a la copie SD.
  virtual uint32_t read(void *data, uint32_t len) override {
    if (!ouvert || !data || !len || !anneau) return 0;
    const uint32_t t0 = millis();
    while (niveau == 0 && !fini && millis() - t0 < 2500) {
      remplir();
      if (niveau == 0) delay(5);
    }
    return rendre(data, len);
  }
  virtual uint32_t readNonBlock(void *data, uint32_t len) override {
    if (!ouvert || !data || !len || !anneau) return 0;
    remplir();
    return rendre(data, len);
  }
  virtual bool loop() override { remplir(); return true; }
  virtual bool seek(int32_t, int) override { return false; }
  virtual bool close() override { if (ouvert) http.end(); ouvert = false; return true; }
  virtual bool isOpen() override { return ouvert; }
  virtual uint32_t getSize() override { return taille; }
  virtual uint32_t getPos() override { return lu; }   // position du DECODEUR
};

// 256 Ko en PSRAM = ~16 s d'avance a 128 kbit/s, contre ~2 s pour le tampon
// SD : de quoi traverser un trou de Wi-Fi sans que le decodeur ait faim.
#define TAMPON_FLUX_OCTETS (256u * 1024u)

// Plus grand numero de piste d'adhan (/mp3/NNNN.mp3) accepte pour une priere.
#define PISTE_MAX 99

void libererBlePourLeSon();   // [3.0.51] definie apres le code BLE

class I2SAudio {
  SPIClass spi{FSPI};
  AudioOutputI2S        *out = nullptr;
  AudioGeneratorMP3     *mp3 = nullptr;
  AudioGeneratorWAV     *wav = nullptr;
  AudioGeneratorOcean   *oce = nullptr;   // [BRUIT BLANC]
  AudioFileSource       *src = nullptr;   // SD ou flux HTTPS
  AudioFileSourceBuffer *buf = nullptr;
  float gain = 0.5f;
  bool  _sdOk = false;
  uint32_t _sdClock = 0;
  bool _paused = false;          // [PLAYER] pause logicielle : pump() suspend le decodage
  char _curPath[64] = {0};       // [PLAYER] fichier en cours (pour /api/audio/status)
  uint8_t *_tamponFlux = nullptr;  // [FLUX] tampon PSRAM, libere par stop()
  bool _flux = false;              // [FLUX] la lecture en cours vient d'Internet
  char _repli[65] = {0};           // [FLUX] copie SD a jouer si le flux lache
                                   // [RITUELS] 64 octets + fin : un repli de rituel en fait jusqu'a 64
  // [FLUX 3.0.62] Adresse ENTIERE et repli du dernier flux qui a joue. Gardes
  // apres stop() (qui vide _curPath, tronque de toute facon) : la fin naturelle
  // d'une sourate en a besoin pour ouvrir la suivante. Videes par playPath().
  char _urlFlux[301] = {0};
  char _repliFlux[65] = {0};
  uint32_t _genFlux = 0;           // +1 a chaque flux lance : qui a lance celui qui finit
  SemaphoreHandle_t _verrou = nullptr;   // [POMPE] recursif : pump() et les commandes partagent le decodeur
  TaskHandle_t _tache = nullptr;         // [POMPE] la tache qui alimente le DMA
 public:
  // ── [POMPE 3.0.55] La pompe audio tourne dans SA tache, plus dans loop() ──
  // Avant, loop() appelait pump() entre deux requetes HTTP. Une requete un peu
  // longue (l'app qui s'ouvre en envoie huit d'un coup) laissait le DMA I2S a
  // sec, et le peripherique rebouclait son dernier tampon : « disque raye »
  // pendant une a deux secondes. Signale par un client le 07/10/2026 sur le
  // Coran en flux, vu par Adel a l'ouverture de l'app. Desormais une tache de
  // priorite 2, sur le coeur de loop(), alimente le DMA quoi que fasse loop().
  // Le decodeur n'est pas reentrant : pump() et les commandes (lecture, arret,
  // pause, etat) prennent le meme verrou recursif. Les ecarts entre deux
  // pompages (audio_ecart_max_ms, audio_sup_dma) se mesurent ici.
  struct Garde {
    I2SAudio *a;
    explicit Garde(I2SAudio *x) : a(x) { if (a->_verrou) xSemaphoreTakeRecursive(a->_verrou, portMAX_DELAY); }
    ~Garde() { if (a->_verrou) xSemaphoreGiveRecursive(a->_verrou); }
  };
  void demarrerPompe() {
    if (_tache) return;
    _verrou = xSemaphoreCreateRecursiveMutex();
    xTaskCreatePinnedToCore([](void *moi) {
      I2SAudio *a = (I2SAudio *)moi;
      uint32_t precedent = 0;
      for (;;) {
        const uint32_t t0 = micros();
        const bool joue = a->isRunning() && g_blocage.actif();
        if (joue && precedent) {
          const uint32_t ecart = t0 - precedent;
          _plusHaut(g_blocage.ecartMaxUs, ecart);
          g_blocage.classer(ecart);
          g_blocage.tours++;
        }
        precedent = joue ? t0 : 0;
        a->pump();
        if (joue) _plusHaut(g_blocage.pumpMaxUs, micros() - t0);
        vTaskDelay(1);
      }
    }, "pompe", 20480, this, 2, &_tache, 1);
    Serial.println("[Audio] pompe lancee dans sa tache");
  }
  uint32_t sdClock() const { return _sdClock; }
  // Bench debit SD : lit `bytes` octets d'un fichier existant et renvoie ko/s.
  // Mesure de la derniere campagne : sert a distinguer DEUX pannes que le
  // debit moyen seul confond.
  //   - carte SD reellement lente  -> toutes les lectures sont un peu lentes,
  //     _benchMaxMs reste petit et proche de la moyenne ;
  //   - temps CPU vole par une autre tache (Wi-Fi, BLE, pile reseau) -> la
  //     plupart des lectures sont a pleine vitesse et quelques-unes durent
  //     tres longtemps : _benchMaxMs explose et _benchStalls compte les gels.
  // A 1 MHz une lecture de 4 Ko prend ~33 ms en regime normal ; on compte donc
  // comme « gel » tout ce qui depasse le double.
  uint32_t _benchMaxMs = 0;    // plus longue lecture de 4 Ko de la campagne
  uint32_t _benchStalls = 0;   // nombre de lectures au-dela de 70 ms
  uint32_t _benchCpuMaxMs = 0; // plus gros vol de CPU vu par la sonde IRAM
  uint32_t benchMaxMs()    const { return _benchMaxMs; }
  uint32_t benchStalls()   const { return _benchStalls; }
  uint32_t benchCpuMaxMs() const { return _benchCpuMaxMs; }

  int sdBenchKBs(const char* path, uint32_t bytes) {
    _benchMaxMs = 0; _benchStalls = 0; _benchCpuMaxMs = 0;
    if (!_sdOk || !SD.exists(path)) return -1;
    File f = SD.open(path, FILE_READ);
    if (!f) return -1;
    static uint8_t tmp[4096];
    uint32_t total = 0, sondeUs = 0, lectures = 0; unsigned long t0 = millis();
    while (total < bytes) {
      unsigned long tl = millis();
      int n = f.read(tmp, sizeof(tmp));
      unsigned long dl = millis() - tl;
      if (dl > _benchMaxMs) _benchMaxMs = dl;
      if (dl > 70) _benchStalls++;
      if (n <= 0) break;
      total += n;
      // Toutes les 8 lectures, 10 ms de sonde CPU. Si la SD gele ET que la
      // sonde est volee dans les memes proportions, c'est le CPU ; si la SD gele
      // et que la sonde ne voit rien, c'est la carte ou le bus.
      if ((++lectures & 7) == 0) {
        const uint32_t vole = tournerEnRond(10000);
        if (vole / 1000 > _benchCpuMaxMs) _benchCpuMaxMs = vole / 1000;
        sondeUs += 10000 + vole;
      }
    }
    unsigned long dt = millis() - t0 - sondeUs / 1000;
    f.close();
    if (dt == 0) return -2;
    return (int)((uint64_t)total / dt);  // octets/ms == ko/s
  }
  bool begin() {
    spi.begin(SD_SCK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);
    // A 1 MHz le debit brut SD (~10-16 Ko/s a cause de la latence par bloc) est trop
    // juste pour le MP3 128 kbps -> le decodeur se vide et s'arrete apres 3-5s. On
    // tente donc des horloges plus hautes D'ABORD (debit x4-x16), avec repli sur
    // 1 MHz si l'init echoue (traces SPI marginales). 5 essais par palier a froid.
    // 1 MHz : le seul clock FIABLE sous charge sur ce PCB (traces SPI marginales).
    // A 16 MHz la lecture isolee marche (1186 ko/s) mais pendant l'audio les lectures
    // se corrompent -> l'adhan meurt en 1ms. On reste donc a 1 MHz.
    _sdOk = false;
    for (int i = 0; i < 5 && !_sdOk; i++) {
      _sdOk = SD.begin(SD_CS_PIN, spi, 1000000);
      if (!_sdOk) { SD.end(); delay(60); }
    }
    if (_sdOk) _sdClock = 1000000;
    Serial.printf("[SD] %s @ %lu Hz\n", _sdOk ? "OK" : "FAIL", (unsigned long)_sdClock);
    if (!out) {
      out = new AudioOutputI2S();
      // [CREPITEMENT] La taille du coussin DMA se decide A CHAQUE LECTURE, voir
      // dimensionnerCoussin() : la memoire libre au moment de jouer n'est pas
      // celle du demarrage.
      dimensionnerCoussin();
      out->SetPinout(I2S_BCLK_PIN, I2S_LRC_PIN, I2S_DIN_PIN);
      out->SetGain(gain);
      Serial.println("[I2S] OK");
    }
    return _sdOk;
  }
  bool sdOk() const { return _sdOk; }
  void volume(int v) {
    if (v < 0) v = 0; if (v > 30) v = 30;
    gain = (v / 30.0f) * 0.8f;
    // [BRUIT BLANC] Le bruit d'ocean a son propre volume. Un adhan regle le sien
    // AVANT de lancer la lecture : applique tout de suite, il ferait hurler
    // l'ocean a cote du berceau pendant sa descente. Il prend effet apres stop().
    if (out && !oce) out->SetGain(gain);
  }
  void volumeBruit(int v) {
    if (oce && out) out->SetGain((constrain(v, 0, 30) / 30.0f) * 0.8f);
  }
  // Position et taille AVANT de tout detruire, pour la fiche de coupure.
  void noterAvantStop(const char *cause) {
    if (!(mp3 || wav)) return;                       // rien ne jouait : pas une coupure
    noterCoupure(cause, _curPath, g_blocage.debutMs, posBytes(), sizeBytes());
  }
  void stop(const char *cause = nullptr) {
    Garde g(this);
    if (cause) noterAvantStop(cause);
    if (mp3) { mp3->stop(); delete mp3; mp3 = nullptr; }
    if (wav) { wav->stop(); delete wav; wav = nullptr; }
    if (oce) {
      // [BRUIT BLANC] Descente de 0,8 s, puis le temps que le DMA se vide : un
      // arret net reveillerait l'enfant. Puis le volume general reprend.
      oce->eteindre();
      _paused = false;
      uint32_t t0 = millis(), fini = 0;
      while (millis() - t0 < 1500) {
        oce->loop();
        if (!fini && oce->eteint()) fini = millis();
        if (fini && millis() - fini > 250) break;
        delay(1);
      }
      oce->stop(); delete oce; oce = nullptr;
      out->SetGain(gain);
    }
    if (buf) { delete buf; buf = nullptr; }
    if (src) { delete src; src = nullptr; }
    // [FLUX] Anneau fourni par nous : personne d'autre ne le libere. APRES
    // la destruction de src, qui l'utilise jusqu'au bout.
    if (_tamponFlux) { heap_caps_free(_tamponFlux); _tamponFlux = nullptr; }
    _flux = false;
    _repli[0] = 0;
    _paused = false;
    _curPath[0] = 0;
    miette("repos");
  }
  // [PLAYER] Pause/reprise : on suspend le DECODAGE (position conservee) mais
  // pump() continue d'alimenter le DMA I2S en SILENCE (voir pump). Sans ce
  // silence, le peripherique I2S rebouclait le dernier tampon -> son de "disque
  // raye". Le flux de silence garde aussi l'ampli synchronise (BCLK continue),
  // donc la reprise est immediate et propre, sans warm-up ni clic.
  void pause()  { Garde g(this); if (isRunning()) _paused = true; }
  void resume() { Garde g(this); _paused = false; }
  bool isPaused() const { return _paused; }
  const char* currentPath() const { return _curPath; }
  // Position/taille en octets du fichier source (progression approximative,
  // suffisante pour une barre de lecture ; MP3 CBR -> quasi lineaire).
  uint32_t posBytes()  { Garde g(this); return src ? (uint32_t)src->getPos()  : 0; }
  uint32_t sizeBytes() { Garde g(this); return src ? (uint32_t)src->getSize() : 0; }
  // ── [CREPITEMENT] Coussin DMA dimensionne a chaque lecture ─────────────────
  // Le canal I2S et ses tampons DMA sont crees a CHAQUE lecture
  // (AudioGeneratorMP3::begin -> AudioOutputI2S::begin -> i2s_new_channel puis
  // i2s_channel_init_std_mode, tous deux sous assert dans la bibliotheque) et
  // detruits a l'arret (AudioOutputI2S::stop -> i2s_del_channel). La memoire
  // interne libre au moment de jouer n'est donc pas celle du demarrage : le BLE
  // d'appairage prend ~60 Ko, le TLS de la synchro de contenu ~45 Ko. Sur la
  // carte du banc le 07/09/2026 : 217 Ko libres un jour, 69 Ko le lendemain.
  // Une allocation ratee = assert = reboot en boucle A CHAQUE ADHAN, chez le
  // client. C'est exactement ce qui arrivait aux modules V2 sans PSRAM.
  // On choisit donc la taille juste avant de jouer, par paliers, avec une
  // marge qui laisse vivre le Wi-Fi et le serveur HTTP pendant la lecture.
  // Le DMA doit etre en RAM interne : la PSRAM ne sert a rien ici.
  // ── [CREPITEMENT] Coussin DMA dimensionne a chaque lecture ─────────────────
  // Le canal I2S et ses tampons DMA sont crees a CHAQUE lecture
  // (AudioGeneratorMP3::begin -> AudioOutputI2S::begin -> i2s_new_channel puis
  // i2s_channel_init_std_mode) et detruits a l'arret. La memoire interne libre
  // au moment de jouer n'est donc pas celle du demarrage.
  //
  // POURQUOI C'EST DANGEREUX : ces deux appels sont sous assert() dans la
  // bibliotheque, et le noyau Arduino ESP32 compile SANS -DNDEBUG. Une seule
  // allocation ratee = abort = la carte redemarre, en pleine priere. C'est
  // exactement ce qui est arrive avec la 3.0.17 : elle visait 16 x 4092 o, et
  // se contentait de verifier la memoire TOTALE libre plus UN bloc. Or le
  // pilote demande 16 blocs SEPARES : apres des heures de Wi-Fi, de TLS et de
  // BLE, la RAM interne est fragmentee, le total suffit, les blocs non.
  //
  // Donc on ne verifie plus, ON ESSAIE : on alloue reellement les blocs du
  // palier, on les libere, et on ne retient le palier que s'ils sont tous
  // venus. Et le plafond redescend a 8 blocs, le meme nombre que le reglage
  // qui a tourne des mois sans un seul redemarrage ; seule leur taille double.
  // 186 ms restent plus du double du pire tour de boucle mesure (82 ms).
  static bool coussinAllouable(int desc, int octets, uint32_t caps) {
    void *essai[16] = {nullptr};
    if (desc > 16) return false;
    bool ok = true;
    for (int i = 0; i < desc && ok; i++) {
      essai[i] = heap_caps_malloc((size_t)octets, caps);
      if (!essai[i]) ok = false;
    }
    for (int i = 0; i < desc; i++) if (essai[i]) heap_caps_free(essai[i]);
    return ok;
  }

  bool dimensionnerCoussin() {
    if (!out) return false;
    const uint32_t caps = MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const size_t libre = heap_caps_get_free_size(caps);
    g_blocage.dmaLibre = (uint32_t)libre;
    struct Palier { int desc, octets; size_t marge; };
    static const Palier paliers[] = {
      { 8, 4092, 40 * 1024},   //  8 x 1023 trames = 186 ms a 44,1 kHz
      { 8, 3072, 32 * 1024},   //  8 x  768        = 139 ms
      { 8, 2048, 24 * 1024},   //  8 x  512        =  93 ms, l'ancien reglage
      { 8, 1024, 12 * 1024},   //  8 x  256        =  46 ms, mieux qu'un reboot
    };
    int desc = 8, octets = 1024;
    bool trouve = false;
    for (const Palier &p : paliers) {
      const size_t besoin = (size_t)p.desc * (size_t)(p.octets + 32);   // tampons + descripteurs
      if (libre >= besoin + p.marge && coussinAllouable(p.desc, p.octets, caps)) {
        desc = p.desc; octets = p.octets; trouve = true; break;
      }
    }
    // [3.0.59] Aucun palier avec sa marge : le plus petit, s'il s'alloue
    // vraiment (8 tampons de 1 Ko + descripteurs). Sinon, ouvrir le canal
    // ferait planter la carte (assert dans i2s_new_channel) : on le dit.
    if (!trouve && !coussinAllouable(8, 1024 + 32, caps)) return false;
    // SetBuffers refuse si le canal est deja ouvert : on garde alors l'actuel.
    if (!out->SetBuffers(desc, octets)) return true;
    g_blocage.dmaMs = (uint32_t)((uint64_t)desc * (uint64_t)(octets / 4) * 1000ULL / 44100ULL);
    Serial.printf("[I2S] coussin %d x %d o = %lu ms (RAM DMA libre %u o)\n",
                  desc, octets, (unsigned long)g_blocage.dmaMs, (unsigned)libre);
    return true;
  }

  bool playPath(const char *path) {
    Garde g(this);
    if (mp3 || wav) {
      char c[40]; snprintf(c, sizeof(c), "nouvelle lecture %.24s", path);
      stop(c);
    } else stop();
    g_blocage.raz();                 // [CREPITEMENT] chaque lecture repart a zero
    libererBlePourLeSon();           // [3.0.51] la RAM du BLE d'arriere-plan revient au canal audio
    _urlFlux[0] = 0;                 // [FLUX 3.0.62] la derniere lecture n'est plus un flux
    _repliFlux[0] = 0;
    if (!_sdOk || !SD.exists(path)) return false;
    strncpy(_curPath, path, sizeof(_curPath) - 1);   // [PLAYER] memorise le fichier
    _curPath[sizeof(_curPath) - 1] = 0;
    miette("ouverture lecture");
    // [PLANTAGE] `new` rend nullptr quand la memoire manque (pas d'exception
    // sur ce noyau). Sans ces controles, on deref un pointeur nul et la carte
    // redemarre en pleine priere. Mieux vaut ne pas jouer que planter.
    src = new AudioFileSourceSDDoux(path);   // [CREPITEMENT] recharges bornees
    if (!src) { Serial.println("[Audio] plus de memoire pour la source"); return false; }
    // Buffer fichier 32 Ko (~2s). Le vrai levier n'est pas la taille mais le DEBIT
    // SD (voir SD.begin plus haut) : un buffer plus gros ne fait que retarder si le
    // debit brut est sous 16 Ko/s (128 kbps).
    buf = new AudioFileSourceBuffer(src, 32768);
    if (!buf) { delete src; src = nullptr;
                Serial.println("[Audio] plus de memoire pour le tampon"); return false; }
    String p = path; p.toLowerCase();
    abandonnerSynchro();
    return lancer(p.endsWith(".wav"));
  }

  // [SYNCHRO] Si un telechargement est en cours, on le fait abandonner et on
  // attend qu'il ait rendu sa memoire (TLS + pile de 32 Ko) : c'est cette
  // memoire-la qui decide de la taille du coussin, juste en dessous.
  void abandonnerSynchro() {
    if (_syncRunning || _sdTestRunning) {
      _syncAbandon = true;
      for (int i = 0; i < 80 && (_syncRunning || _sdTestRunning); i++) delay(10);   // au plus 800 ms
      _syncAbandon = false;
    }
  }

  // Cree le decodeur sur `buf` (SD) ou sur la source de flux, qui porte son
  // propre anneau, et amorce l'ampli. Commun a la SD et
  // au flux : c'est la partie delicate (assert de la bibliotheque sur le DMA),
  // elle ne doit exister qu'a un seul endroit.
  bool lancer(bool estWav) {
    bool ok;
    // [CREPITEMENT] juste avant que begin() ne cree le canal. [3.0.59] Pas de
    // RAM DMA pour le plus petit coussin : on n'ouvre PAS le canal (ce serait
    // la panique), on rend la main ; un adhan fera redemarrer la carte.
    if (!dimensionnerCoussin()) {
      g_ramAudioManque = true;
      Serial.printf("[Audio] RAM DMA insuffisante (%u o) : canal non ouvert\n", (unsigned)g_blocage.dmaLibre);
      stop();                        // libere source et tampon (sa miette dit « repos »)
      miette("RAM audio insuffisante", g_blocage.dmaLibre);   // apres stop : c'est elle qu'on veut lire
      return false;
    }
    // [PLANTAGE] C'est ICI que ca casse quand ca casse : begin() appelle
    // i2s_new_channel puis i2s_channel_init_std_mode, tous deux sous assert().
    // La miette porte la RAM DMA libre : si la carte redemarre sur cette
    // etape, le diagnostic dira combien il en restait.
    miette("ouverture canal audio", g_blocage.dmaLibre);
    if (estWav) {
      wav = new AudioGeneratorWAV();
      if (!wav) { stop(); Serial.println("[Audio] plus de memoire pour le decodeur"); return false; }
      ok = wav->begin(buf ? (AudioFileSource *)buf : src, out);
    } else {
      mp3 = new AudioGeneratorMP3();
      if (!mp3) { stop(); Serial.println("[Audio] plus de memoire pour le decodeur"); return false; }
      ok = mp3->begin(buf ? (AudioFileSource *)buf : src, out);
    }
    miette(ok ? "lecture" : "lecture refusee");
    // Anti "debut coupe" : recreer le canal I2S redemarre BCLK -> le MAX98357A se
    // resynchronise (~0.8s) en avalant le debut. On lui envoie ~900ms de silence
    // propre AVANT le contenu (rien n'est encore decode) : l'ampli se cale, puis la
    // voix demarre entiere. delay(1) quand le DMA est plein pour NE PAS pegger le CPU
    // (un busy-loop sans yield affamait le watchdog -> crash).
    if (ok && out) {
      int16_t silence[2] = {0, 0};
      unsigned long t0 = millis();
      while (millis() - t0 < 900) {
        if (!out->ConsumeSample(silence)) delay(1);
      }
    }
    return ok;
  }
  // [FLUX] Lit une URL HTTPS. Rend 1 si le flux joue, 2 si la copie SD `repli`
  // a pris le relais, 0 si rien ne joue. Le repli sert deux fois : si le flux
  // ne demarre pas (pas de Wi-Fi, serveur absent, refus), et s'il se coupe en
  // route (voir pump()).
  int playUrl(const char *url, const char *repli) {
    Garde g(this);
    char repliCopie[sizeof(_repli)] = {0};
    if (repli && *repli) strncpy(repliCopie, repli, sizeof(repliCopie) - 1);
    if (mp3 || wav) stop("nouvelle lecture flux"); else stop();
    _urlFlux[0] = 0;                // [FLUX 3.0.62] rempli seulement si celui-ci joue
    _repliFlux[0] = 0;
    g_blocage.raz();
    auto versRepli = [&](const char *pourquoi) -> int {
      Serial.printf("[FLUX] %s -> %s\n", pourquoi, repliCopie[0] ? repliCopie : "aucun repli");
      if (repliCopie[0] && playPath(repliCopie)) return 2;
      return 0;
    };
    if (WiFi.status() != WL_CONNECTED) return versRepli("pas de Wi-Fi");
    abandonnerSynchro();            // le TLS du flux a besoin de la memoire de la synchro
    miette("ouverture flux");
    AudioFileSourceHTTPS *h = new AudioFileSourceHTTPS();
    if (!h) return versRepli("plus de memoire pour la source");
    if (!h->open(url)) { delete h; return versRepli("flux injoignable"); }
    src = h;
    uint32_t cap = TAMPON_FLUX_OCTETS;
    _tamponFlux = (uint8_t *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!_tamponFlux) {                  // sans PSRAM : comme la SD
      cap = 32768;
      _tamponFlux = (uint8_t *)heap_caps_malloc(cap, MALLOC_CAP_8BIT);
    }
    if (!_tamponFlux) { stop(); return versRepli("plus de memoire pour le tampon"); }
    h->fournirAnneau(_tamponFlux, cap);
    _flux = true;
    strncpy(_repli, repliCopie, sizeof(_repli) - 1);
    // /api/audio/status ne garde que 63 caracteres : on marque la source et on
    // garde la FIN de l'URL, celle qui nomme le recitateur et la sourate.
    const size_t n = strlen(url);
    snprintf(_curPath, sizeof(_curPath), "flux:%s", n > 57 ? url + n - 57 : url);
    // Precharge ~4 s de son (64 Ko a 128 kbit/s) avant de lancer le decodeur :
    // sans avance, le premier creux du Wi-Fi tombe tout de suite en panne seche.
    const uint32_t visee = cap / 4, t0 = millis();
    while (h->niveauTampon() < visee && !h->termine() && millis() - t0 < 6000) {
      h->remplir();
      delay(2);
    }
    Serial.printf("[FLUX] ouvert, %lu octets annonces, %lu precharges en %lu ms, tampon %lu Ko\n",
                  (unsigned long)src->getSize(), (unsigned long)h->niveauTampon(),
                  (unsigned long)(millis() - t0), (unsigned long)(cap / 1024));
    if (h->niveauTampon() == 0) { stop(); return versRepli("flux muet"); }
    if (!h->sauterId3()) { stop(); return versRepli("etiquette ID3 illisible"); }
    String u = url; u.toLowerCase();
    if (!lancer(u.endsWith(".wav"))) { stop(); return versRepli("decodeur refuse"); }
    strncpy(_urlFlux, url, sizeof(_urlFlux) - 1);
    _urlFlux[sizeof(_urlFlux) - 1] = 0;
    strncpy(_repliFlux, repliCopie, sizeof(_repliFlux) - 1);
    _repliFlux[sizeof(_repliFlux) - 1] = 0;
    _genFlux++;
    return 1;
  }
  // [BRUIT BLANC] Lance le bruit d'ocean. Ni carte SD ni Wi-Fi. Pas les 900 ms de
  // silence de lancer() : le son monte deja en 4 s, l'ampli a le temps de se caler.
  bool jouerBruit(int vol) {
    Garde g(this);
    if (mp3 || wav) stop("bruit blanc"); else stop();
    if (!out) return false;
    g_blocage.raz();
    libererBlePourLeSon();
    _urlFlux[0] = 0;
    _repliFlux[0] = 0;
    abandonnerSynchro();
    if (!dimensionnerCoussin()) { miette("RAM audio insuffisante", g_blocage.dmaLibre); return false; }
    oce = new AudioGeneratorOcean();
    if (!oce) return false;
    volumeBruit(vol);
    miette("ouverture canal audio", g_blocage.dmaLibre);
    if (!oce->begin(nullptr, out)) { delete oce; oce = nullptr; out->SetGain(gain); miette("repos"); return false; }
    miette("bruit blanc");
    return true;
  }
  bool estBruit() { Garde g(this); return oce && oce->isRunning(); }
  bool isStream() const { return _flux; }
  const char* urlFlux() const { return _urlFlux; }
  const char* repliFlux() const { return _repliFlux; }
  uint32_t genFlux() const { return _genFlux; }

  // Rend VRAI seulement si le fichier existe et que la lecture a demarre. La
  // version precedente ne rendait rien : un numero de piste inexistant passait
  // pour un succes, et tout le monde en aval annonçait une lecture silencieuse.
  bool playTrackNum(int track) {
    char path[24];
    snprintf(path, sizeof(path), "/mp3/%04d.mp3", track);
    if (playPath(path)) return true;
    snprintf(path, sizeof(path), "/MP3/%04d.mp3", track);
    return playPath(path);
  }
  bool isRunning() { Garde g(this); return (mp3 && mp3->isRunning()) || (wav && wav->isRunning()) || (oce && oce->isRunning()); }
  void pump() {
    Garde g(this);
    if (_paused) {
      // [PLAYER] En pause : on ne decode plus (position conservee), mais on
      // REMPLIT le DMA I2S de silence pour eviter que le peripherique reboucle
      // le dernier tampon (son de "disque raye"). ConsumeSample renvoie false
      // quand le tampon est plein -> boucle bornee, non bloquante.
      if (out) { int16_t s[2] = {0, 0}; while (out->ConsumeSample(s)) {} }
      return;
    }
    if (oce) { oce->loop(); return; }      // [BRUIT BLANC] ni fin ni panne possible
    // Le decodeur rend faux a la fin du fichier, mais AUSSI quand la source ne
    // lui donne plus rien (trois lectures SD a zero octet de suite). La position
    // fait la difference : a moins de 8 Ko de la fin, c'est la fin.
    if (mp3 && mp3->isRunning()) {
      if (!mp3->loop()) {
        const bool fin = sizeBytes() && posBytes() + 8192 >= sizeBytes();
        if (_flux && !fin) {
          // [FLUX] Coupure en route : on ne laisse pas le silence, on bascule
          // sur la copie SD si l'appelant en a donne une.
          char r[sizeof(_repli)]; strncpy(r, _repli, sizeof(r)); r[sizeof(r) - 1] = 0;
          stop("flux interrompu");
          if (r[0]) { Serial.printf("[FLUX] coupure -> repli %s\n", r); playPath(r); }
        } else {
          stop(fin ? (_flux ? "fin du flux" : "fin du fichier") : "decodeur : la carte SD ne repond plus");
        }
      }
    }
    if (wav && wav->isRunning()) {
      if (!wav->loop()) stop((sizeBytes() && posBytes() + 8192 >= sizeBytes()) ? "fin du fichier" : "decodeur : la carte SD ne repond plus");
    }
  }
};

I2SAudio audio;

// ── [BRUIT BLANC] ───────────────────────────────────────────────────────────
// Bruit d'ocean pour endormir un bebe, demande d'Adel pour SA box (11/12/2026).
// N'existe que si « bruit_ok » est vrai en NVS. Cette cle n'est posee que par une
// compilation faite expres (-DBRUIT_BLANC_DEFAUT=1) et survit aux mises a jour :
// partout ailleurs la route repond 404 et le bouton se comporte comme avant.
#ifndef BRUIT_BLANC_DEFAUT
#define BRUIT_BLANC_DEFAUT 0
#endif
#define BRUIT_VOLUME_DEFAUT 4
#define BRUIT_REPRISE_MAX_MS (20UL * 60UL * 1000UL)
bool g_bruitPermis = false;
int  g_bruitVol = BRUIT_VOLUME_DEFAUT;   // 0..30, separe du volume general
uint32_t g_bruitReprise = 0;             // millis() de l'adhan qui l'a interrompu, 0 = rien a reprendre
bool bruitLancer(const char *qui);
void bruitTick();
void handleBruit();

// Broche d interruption du RTC RX-8025T (/INT -> cette broche)
#ifndef RTC_INT_PIN
#define RTC_INT_PIN 7
#endif

// Alarm scheduling state
volatile bool rtcAlarmFlag = false;

// ── [COUPURES] Confiance dans l'heure (voir V2 2.3.29) ──────────────────────
static bool _timeTrusted = false;
static bool _timeApprox  = false;
static inline bool timeUsable() { return _timeTrusted || _timeApprox; }
int scheduledPrayerIndex = 0;  // 1-based prayer index (1=Fajr,2=Sunrise,...6=Isha)
DateTime scheduledPrayerTime;
// Software fallback alarm (millis target) to trigger prayer if RTC interrupt fails
unsigned long softwareAlarmAt = 0;
// Persistent option: force playing track 1 for all prayers
bool forcePlayTrack1 = false;
// Signal "rebooter en mode appairage BLE" via memoire RTC : survit a ESP.restart()
// (contrairement a NVS/prefs qui peut echouer si deja ouvert en runtime).
// IMPORTANT : RTC_NOINIT_ATTR (PAS RTC_DATA_ATTR) -> le code de demarrage NE le
// re-initialise PAS a chaque reboot ; c'est ce qui lui permet de survivre au restart.
#define PAIR_BOOT_MAGIC 0x50414952UL  // "PAIR"
RTC_NOINIT_ATTR uint32_t g_pairBootMagic;
// [RATTRAPAGE 3.0.59] Un adhan en train de demarrer quand la carte redemarre
// (RAM DMA insuffisante, plantage, chien de garde) est rejoue au redemarrage,
// s'il reste dans les 10 minutes de la priere. Memoire RTC : survit a un
// redemarrage logiciel, pas a une coupure de courant.
#define ADHAN_EN_COURS_MAGIC 0x41444841UL  // "ADHA"
RTC_NOINIT_ATTR uint32_t g_adhanEnCours;
RTC_NOINIT_ATTR uint32_t g_adhanEnCoursA;   // heure locale (unix) de la priere
RTC_NOINIT_ATTR int32_t  g_adhanEnCoursIdx; // 1 = Fajr ... 6 = Isha
// Global LED brightness (0-100, default 50%)
int ledBrightness = 50;
// Track sequence: adhan plays first, then duaa (track 1) plays after adhan finishes
bool shouldPlayDuaaAfterAdhan = false;
int adhanTrackBeforeDuaa = 0;
// LED scene saved before prayer adhan started (-1 = none saved)
int prayerPrevLedScenario = -1;

// LED / button state
// Scene mapping:
// 0..6 : static colors (off, red, pink, blue, violet, green, yellow)
// 7    : BLINK (reserved for AP/config indication)
// 8    : dynamic hue (all LEDs same color, hue cycling)
// 9    : dynamic palette fade (all LEDs fade between palette colors)
int ledScenario = 8;  // start with dynamic hue by default
// Couleur RGB libre (roue chromatique de l'app). Quand active, prime sur le scénario.
bool ledCustomActive = false;
uint8_t ledCustomR = 255, ledCustomG = 200, ledCustomB = 0;
// [V2] Sauvegarde NVS differee de la couleur libre : la roue chromatique envoie
// des dizaines de POST/s ; on ecrit la flash une seule fois apres la fin du geste.
volatile bool _ledDirty = false;
unsigned long _ledDirtyAt = 0;
bool isPlaying = false;
// [RITUELS] La lecture en cours vient d'un rituel. Avec ses fichiers SD
// (contenu, repli), tronques comme g_coupure.fichier : a leur fin,
// onPlaybackFinished() n'enchaine pas la sourate suivante.
bool g_lectureRituel = false;
char g_rituelFichiers[2][sizeof(Coupure::fichier)] = {};
// [FLUX 3.0.62] Numero (audio.genFlux) du flux lance par le rituel, 0 s'il joue
// un fichier de la carte. Un flux tronque dans g_coupure.fichier ne se reconnait
// pas : toutes les sourates d'un recitateur y commencent par la meme adresse.
uint32_t g_rituelGenFlux = 0;
// ledc PWM channel for LED brightness
const int LEDC_CHANNEL = 0;
const int LEDC_FREQ = 5000;
const int LEDC_RES = 8;  // 0-255

// Forward declarations for new HTTP handlers
void handleSetRTC();
void handleSetAlarmTest();
void handleCancelAlarms();
void handleShowNextAlarm();
void handleShowLoc();
void handleShowTime();
void handlePlayTrack();
void handleGetAzkarCoran();
void handleSetAzkarCoran();
void handleGetRituels();      // [RITUELS] liste + horaires du jour
void handleSetRituels();      // [RITUELS] remplace toute la liste
void handleContentSync();
void handleContentStatus();
void handleSdTest();        // [SD TEST] banc d'ecriture de la carte SD, par le reseau (3.0.54)
void handleAudioDelete();
void handleAudioList();
void handleAudioStatus();
void handleLedStatus();     // [ETAT REEL] etat LED complet pour l'app   // [PLAYER] etat de lecture
void handleAudioPause();    // [PLAYER] pause
void handleAudioResume();   // [PLAYER] reprise
void handleDiag();
void handleBouton();          // [BOUTON] couper / rallumer le capteur tactile
void handlePlayFile();
void handleAudioStream();   // [FLUX] lecture d'une URL HTTPS, repli SD
void handleStopPlay();
bool tryReinitSD();
bool playTrack(int track);
void handleSetVolume();
void handleMosqueeGet();      // [MOSQUEE] etat du mode demonstration
void handleMosqueeSet();      // [MOSQUEE] activer / regler le mode demonstration
void handleFactoryStatus();   // [USINE] ce que la carte garde d'un atelier ou d'un client
void handleFactoryReset();    // [USINE] remise a zero par le reseau, jeton + confirmation
void handleGetVolume();
void handleSetBrightness();
void handleGetBrightness();
void handleSetLedScenario();
void handleSetLedRgb();
void handleConnectWifi();
void handleScanWifi();
void handleDisconnectWifi();
void handleMawaqitConfig();
void handleMawaqitClear();
void handleMawaqitSync();
bool performMawaqitSync(String &errorMsg);
void handleCalculationConfig();
void handleAdhanConfig();
bool syncTimeFromNtp(unsigned long timeoutMs = 10000);
void handleDumpStatus();
// [SAUT 3.0.60] Qui reprogramme l'alarme : compte par origine depuis le
// demarrage, rendu par /api/journal. Deux prieres sautees le meme soir
// (21/10/2026) : il faut savoir QUI reprogramme, et a quelle frequence.
static const char *const kAppelants[] = {"?", "appli (heure)", "NTP auto", "connexion Wi-Fi",
  "Wi-Fi revenu", "position", "fuseau", "calcul", "Mawaqit", "heure d'ete", "setrtc",
  "demarrage", "apres alarme", "heure non fiable", "sync_time", "Bluetooth", "console"};
#define N_APPELANTS 17
static uint16_t g_reprogN[N_APPELANTS] = {0};
static uint32_t g_reprogQuand[N_APPELANTS] = {0};
void scheduleNextPrayerAlarm(uint8_t appelant = 0);
bool garderPriereEchue(const DateTime &now, uint8_t appelant);   // [SAUT 3.0.60]
bool rearmerPriereEchue(const DateTime &now, uint8_t appelant);  // [SAUT 3.0.60] apres un redemarrage
// [SAUT 3.0.60] Derniere priere declenchee, temoin en RAM : la garde ne doit
// pas dependre de la seule NVS (une ecriture refusee, memoire pleine, ferait
// rejouer l'adhan toutes les minutes jusqu'a p + 10 min).
static uint8_t  g_declencheIdx = 0;
static uint32_t g_declencheA = 0;
static bool     g_alarmeTest = false;   // alarme posee par /set_alarm_test ou la console : pas une priere calculee
void rattraperAdhanInterrompu();   // [RATTRAPAGE 3.0.59]
void handleJournal();              // [JOURNAL 3.0.60] journal des adhans, lecture seule
bool computeNextPrayer(const DateTime &now, DateTime &nextDt, int &idx);
void handleLedTest();
void handleMqttConfig();
void handleWifiStatus();
void handleOtaUpload();
void handleOtaUploadComplete();
void handleDeviceInfo();
bool requireApiKey();
void setupOTA();
void setupServerRoutes();
void mqttCallback(char *topic, byte *payload, unsigned int len);
void reconnectMQTT();
void mqttPublishStatus();
void mqttPublishPrayerFired(int prayerIndex);
void stopConfigAP();
#if ENABLE_BLE
void startBLEProvisioning(bool clignoter = true);
void stopBLEProvisioning();
static void bancCommande(String c);   // [BANC] pilotage par le cable USB
void handleBLEProvisioning();
#endif
void getCalculationAngles(double &fajrAngle, double &ishaAngle, String &methodName);
int ecoleAsr();
int regleHauteLatitude();   // [HAUTE LAT 3.0.61]
void scanI2CBusAndReport();
void probeIP5306();
bool getPrayerPlaybackForIndex(int prayerIndex, int &trackToPlay, bool &playDuaaAfter);

// LED timing and bit-bang functions removed - using Adafruit_NeoPixel instead

// HSV (8-bit) -> RGB helper (no white channel)
static inline void hsv2rgb(uint8_t h, uint8_t s, uint8_t v, uint8_t &r, uint8_t &g, uint8_t &b) {
  if (s == 0) {
    r = g = b = v;
    return;
  }
  uint8_t region = h / 43;  // 0..5
  uint8_t remainder = (h - (region * 43)) * 6;
  uint8_t p = (v * (255 - s)) >> 8;
  uint8_t q = (v * (255 - ((s * remainder) >> 8))) >> 8;
  uint8_t t = (v * (255 - ((s * (255 - remainder)) >> 8))) >> 8;
  switch (region) {
    case 0:
      r = v;
      g = t;
      b = p;
      break;
    case 1:
      r = q;
      g = v;
      b = p;
      break;
    case 2:
      r = p;
      g = v;
      b = t;
      break;
    case 3:
      r = p;
      g = q;
      b = v;
      break;
    case 4:
      r = t;
      g = p;
      b = v;
      break;
    default:
      r = v;
      g = p;
      b = q;
      break;
  }
}

// Forward declarations for functions defined later but used above
bool rtcSetAlarmDaily(uint8_t hour, uint8_t minute);
void rtcDisableAlarms();

// ---- Fuseau horaire et heure d'ete (voir la section « HEURE » plus bas) ----
int  dernierDimancheDuMois(int annee, int mois);
bool heureEteEurope(const DateTime &utc);
bool heureEteActive(const DateTime &utc);   // heureEteEurope() ET regle activee
int  offsetLocalMin(const DateTime &utc);
DateTime heureLocale(const DateTime &utc);
DateTime heureUtc(const DateTime &local);
DateTime localNow();
void chargerFuseau();
void migrerRtcVersUtc();
bool loadStoredLocation(double &outLat, double &outLon, double &outAcc);
void stopPlay(const char *cause = "autre");
bool playTrack(int track);

// LED helper using driver API (some cores don't expose ledcSetup/ledcAttachPin)
static inline void setLedDuty(uint32_t duty) {
  // If using an addressable strip driven by the native protocol, don't use LEDC
  // on the data pin — that would corrupt the data stream and can cause the
  // first pixel to flicker. Only apply PWM duty when not using addressable LEDs.
  if (useAddressableLEDs) return;
  uint32_t max = (1u << LEDC_RES) - 1u;
  if (duty > max) duty = max;
  ledc_set_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)LEDC_CHANNEL, duty);
  ledc_update_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)LEDC_CHANNEL);
}

// Helper: set all addressable pixels to RGB
static inline void stripSetAll(uint8_t r, uint8_t g, uint8_t b) {
  // Apply global brightness scaling
  r = (r * ledBrightness) / 100;
  g = (g * ledBrightness) / 100;
  b = (b * ledBrightness) / 100;
  // Set all pixels via Adafruit_NeoPixel
  for (uint16_t i = 0; i < LED_NUM; i++) {
    leds.setPixelColor(i, r, g, b);
  }
  leds.show();
}

// Forcefully clear the strip
static void clearStrip() {
  for (int i = 0; i < 3; i++) {
    stripSetAll(0, 0, 0);
    delay(20);
  }
  delay(120);
}

// LED test timer (non-blocking): when >0, overrides scenario until expiry
unsigned long ledTestUntil = 0;
int prevLedScenario = -1;

// static color table (R,G,B) for WS2812B RGB LEDs
static const uint8_t STATIC_COLORS[][3] = {
  { 0, 0, 0 },      // off
  { 255, 0, 0 },    // red
  { 255, 0, 180 },  // pink
  { 0, 60, 255 },   // blue
  { 180, 0, 255 },  // violet
  { 0, 255, 0 },    // green
  { 255, 255, 0 },  // yellow
};
static const uint8_t NUM_STATIC_COLORS = sizeof(STATIC_COLORS) / sizeof(STATIC_COLORS[0]);
const int BLINK_INDEX = 7;
const int DYN_HUE_INDEX = 8;
const int DYN_FADE_INDEX = 9;
const int SCENE_PRAYER = 10;
const int SCENE_STARS  = 11;   // ex-« Respiration » : ciel etoile
const int SCENE_CANDLE = 12;
const int SCENE_WAVE   = 13;   // vague de couleur qui fait le tour du boitier
const int SCENE_DAWN   = 14;   // aube : degrade tres lent nuit -> jour
const int TOTAL_SCENES = 15;


// Simple webpage (served from RAM) — improved multi‑page UI with CSS
const char index_html[] PROGMEM = R"HTML(
<!DOCTYPE html><html lang="fr"><head>
<meta charset="UTF-8"><meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>AdhanBox — Dépannage</title>
<style>
  *{box-sizing:border-box;margin:0;padding:0}
  body{font-family:-apple-system,system-ui,sans-serif;background:#0f1512;color:#eaf2ed;padding:18px;max-width:520px;margin:0 auto;line-height:1.5}
  header{text-align:center;margin:10px 0 22px}
  header .ar{font-size:26px;color:#EBD9A8}
  header h1{font-size:20px;margin-top:2px}
  header .info{font-size:12.5px;color:#9fb0a7;margin-top:8px}
  .card{background:#16201b;border:1px solid #26332c;border-radius:16px;padding:18px;margin-bottom:16px}
  .card h2{font-size:15px;margin-bottom:6px}
  .card p.hint{font-size:13px;color:#9fb0a7;margin-bottom:12px}
  button,.btn{display:block;width:100%;border:none;border-radius:12px;padding:16px;font-size:16px;font-weight:600;cursor:pointer;color:#fff;text-align:center;text-decoration:none}
  .btn-pair{background:#3B82F6;font-size:18px;padding:20px}
  .btn-emerald{background:#12A67B}
  .btn-ghost{background:transparent;border:1px solid #26332c;color:#eaf2ed;font-weight:500}
  .btn-red{background:#EF4444}
  .btn-row{display:flex;gap:10px;margin-top:10px}
  .btn-row button{margin:0}
  .msg{font-size:13px;color:#9fb0a7;margin-top:10px;min-height:16px}
  input{width:100%;padding:14px;border-radius:12px;border:1px solid #26332c;background:#0f1512;color:#fff;font-size:16px;margin-top:8px}
  .net{display:flex;justify-content:space-between;align-items:center;padding:12px 14px;border:1px solid #26332c;border-radius:10px;margin-top:8px;cursor:pointer}
  .net:active{background:#0f1512}
  .net .lock{color:#9fb0a7;font-size:13px}
  .hidden{display:none}
  a.update{display:block;text-align:center;color:#EBD9A8;font-size:14px;margin-top:12px}
</style></head><body>
<header>
  <div class="ar">أذان</div>
  <h1>AdhanBox — Dépannage</h1>
  <div class="info" id="devInfo">Chargement…</div>
</header>

<div class="card">
  <h2>📱 Connecter à l'application</h2>
  <p class="hint">Passe la box en mode appairage pour l'ajouter (ou la ré-ajouter) dans l'app AdhanBox — même depuis un autre téléphone du foyer.</p>
  <button class="btn-pair" id="pairBtn">Appairer avec l'app (Bluetooth)</button>
  <div class="msg" id="pairMsg"></div>
</div>

<div class="card">
  <h2>📶 Réseau Wi-Fi</h2>
  <p class="hint">Configurer ou changer le réseau Wi-Fi de la box.</p>
  <button class="btn-ghost" id="scanBtn">Rechercher les réseaux</button>
  <div id="netList"></div>
  <div id="wifiForm" class="hidden">
    <input id="ssid" type="text" readonly>
    <input id="pass" type="password" placeholder="Mot de passe Wi-Fi">
    <div class="btn-row">
      <button class="btn-ghost" id="wifiCancel">Annuler</button>
      <button class="btn-emerald" id="wifiConnect">Se connecter</button>
    </div>
  </div>
  <div class="msg" id="wifiMsg"></div>
</div>

<div class="card">
  <h2>🔧 Vérifications</h2>
  <p class="hint">Tester le haut-parleur, ou mettre à jour le logiciel.</p>
  <div class="btn-row">
    <button class="btn-emerald" id="testBtn">▶ Tester l'adhan</button>
    <button class="btn-red" id="stopBtn">■ Arrêter</button>
  </div>
  <a class="update" href="/update">Mise à jour du logiciel (firmware) →</a>
  <div class="msg" id="testMsg"></div>
</div>

<div class="card">
  <h2>👆 Bouton tactile</h2>
  <p class="hint">Le bouton du boîtier arrête le son en cours et change la scène
  lumineuse. Sur certains boîtiers, le capteur se déclenche tout seul quand le
  son est fort : l'adhan s'arrête alors sans que personne n'y touche. Le couper
  règle le problème — l'application continue de tout commander.</p>
  <p>État actuel : <b id="btnEtat">…</b></p>
  <div class="btn-row">
    <button class="btn-red" id="btnCouper">Désactiver le bouton</button>
    <button class="btn-emerald" id="btnRallumer">Réactiver le bouton</button>
  </div>
  <div class="msg" id="btnMsg"></div>
</div>

<div class="card hidden" id="bruitCard">
  <h2>🌊 Bruit d'océan</h2>
  <p class="hint">Pour endormir bébé. Deux appuis rapides sur le bouton de la box
  le lancent, un appui l'arrête. L'adhan passe devant, puis l'océan reprend.</p>
  <div class="btn-row">
    <button class="btn-emerald" id="bruitOn">▶ Lancer</button>
    <button class="btn-red" id="bruitOff">■ Arrêter</button>
  </div>
  <p>Volume : <b id="bruitVolTxt">…</b></p>
  <input type="range" id="bruitVol" min="1" max="20" step="1">
  <div class="msg" id="bruitMsg"></div>
</div>

<div class="card hidden" id="usineCard">
  <h2>🧹 Remise à zéro</h2>
  <p class="hint">Avant de donner ou de revendre ce boîtier : efface le Wi-Fi
  enregistré, la mosquée choisie, tous les réglages, et régénère ses clés
  d'accès. Le contenu de la carte SD n'est pas touché. C'est sans retour.</p>
  <p class="hint">Pour confirmer, recopie l'identifiant de la carte :
  <b id="usineId">…</b></p>
  <input id="usineConfirm" placeholder="identifiant de la carte" autocomplete="off">
  <div class="btn-row">
    <button class="btn-red" id="usineBtn">Tout effacer</button>
  </div>
  <div class="msg" id="usineMsg"></div>
</div>

<script>
  function $(id){return document.getElementById(id);}
  fetch('/api/device/info').then(function(r){return r.json();}).then(function(j){
    $('devInfo').textContent = 'Version '+(j.version||'?')+' · '+(j.hostname||location.hostname);
    // La remise a zero n'apparait que si device/info nous rend le jeton, ce
    // qu'il ne fait que pendant la fenetre d'appairage : mode point d'acces, ou
    // les dix minutes qui suivent le demarrage. Cette page est OUVERTE a tout
    // le reseau - sans cette condition, n'importe qui sur le Wi-Fi d'une
    // mosquee pourrait vider la boite en pleine demonstration. Exiger un
    // debranchement, c'est exiger l'acces physique au boitier : c'est le bon
    // critere pour un effacement definitif.
    if (j.token) {
      window.__jeton = j.token;
      $('usineId').textContent = j.device_id || '?';
      $('usineCard').classList.remove('hidden');
    }
  }).catch(function(){ $('devInfo').textContent = location.hostname; });

  $('pairBtn').onclick=function(){
    var b=this; $('pairMsg').textContent='Démarrage du Bluetooth…'; b.disabled=true;
    fetch('/api/pair').then(function(r){return r.json();}).then(function(){
      $('pairMsg').textContent="Bluetooth actif (~5 min). Ouvrez l'app → Réglages → Associer un autre appareil, puis patientez sur l'écran Bluetooth.";
    }).catch(function(){ $('pairMsg').textContent='Erreur. Réessayez.'; b.disabled=false; });
  };

  $('scanBtn').onclick=function(){
    var b=this; b.textContent='Recherche…'; b.disabled=true; $('netList').innerHTML=''; $('wifiMsg').textContent='';
    fetch('/scan_wifi').then(function(r){return r.json();}).then(function(list){
      b.textContent='Rechercher les réseaux'; b.disabled=false;
      list.sort(function(a,c){return c.rssi-a.rssi;});
      var seen={};
      list.forEach(function(net){
        if(!net.ssid||seen[net.ssid])return; seen[net.ssid]=1;
        var d=document.createElement('div'); d.className='net';
        d.innerHTML='<span></span><span class="lock">'+(net.secure?'🔒':'')+'</span>';
        d.firstChild.textContent=net.ssid;
        d.onclick=function(){ $('ssid').value=net.ssid; $('pass').value=''; $('wifiForm').classList.remove('hidden'); $('pass').focus(); };
        $('netList').appendChild(d);
      });
      if(!$('netList').children.length) $('wifiMsg').textContent='Aucun réseau trouvé.';
    }).catch(function(){ b.textContent='Rechercher les réseaux'; b.disabled=false; $('wifiMsg').textContent='Erreur de scan.'; });
  };
  $('wifiCancel').onclick=function(){ $('wifiForm').classList.add('hidden'); };
  $('wifiConnect').onclick=function(){
    var b=this; var ssid=$('ssid').value.trim(); var pass=$('pass').value||'';
    if(!ssid)return;
    $('wifiMsg').textContent='Connexion à '+ssid+'…'; b.disabled=true;
    fetch('/connect_wifi',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:ssid,pass:pass})})
      .then(function(r){return r.text();}).then(function(t){
        b.disabled=false;
        if(t&&(t.indexOf('Connected')>=0||t.indexOf('Already connected')>=0)){
          $('wifiMsg').textContent='✅ Connecté à '+ssid+' !';
          $('wifiForm').classList.add('hidden');
        } else { $('wifiMsg').textContent='❌ Échec : '+t; }
      }).catch(function(){ b.disabled=false; $('wifiMsg').textContent='Erreur de connexion.'; });
  };

  $('testBtn').onclick=function(){ $('testMsg').textContent="Lecture de l'adhan…"; fetch('/play?track=2').catch(function(){}); };
  $('stopBtn').onclick=function(){ $('testMsg').textContent=''; fetch('/stopplay').catch(function(){}); };

  // ── Bouton tactile : lire l'etat, puis l'activer ou le couper ──
  // NB : que des fonctions ANONYMES ici. Une declaration « function nom(){} »
  // en debut de ligne, meme au milieu de cette chaine HTML, est ramassee par
  // le generateur de prototypes d'Arduino, qui en fait du C++ invalide en tete
  // de fichier et casse la compilation. Tout le reste du script suit deja
  // cette regle.
  var btnPeindre = function(actif){
    $('btnEtat').textContent = actif ? 'activé' : 'désactivé';
    $('btnCouper').disabled = !actif;
    $('btnRallumer').disabled = actif;
  };
  var btnLire = function(){
    fetch('/api/bouton').then(function(r){return r.json();})
      .then(function(j){ btnPeindre(j.bouton_actif === 1); })
      .catch(function(){ $('btnEtat').textContent = 'inconnu'; });
  };
  var btnRegler = function(actif){
    $('btnMsg').textContent = '…';
    fetch('/api/bouton?actif=' + (actif ? 1 : 0))
      .then(function(r){return r.json();})
      .then(function(j){
        btnPeindre(j.bouton_actif === 1);
        $('btnMsg').textContent = j.bouton_actif
          ? '✅ Le bouton du boîtier fonctionne de nouveau.'
          : '✅ Bouton coupé. Passez par l\'application pour arrêter le son ou changer la lumière.';
      })
      .catch(function(){ $('btnMsg').textContent = '❌ Le boîtier n\'a pas répondu.'; });
  };
  $('btnCouper').onclick = function(){ btnRegler(false); };
  $('btnRallumer').onclick = function(){ btnRegler(true); };
  btnLire();

  // ── Bruit d'ocean : la carte n'apparait que sur les box qui l'ont ──
  var bruitPeindre = function(j){
    $('bruitCard').classList.remove('hidden');
    $('bruitVol').value = j.volume;
    $('bruitVolTxt').textContent = j.volume;
    $('bruitMsg').textContent = j.bruit_actif ? '🌊 En cours' : (j.apres_adhan ? "Reprend après l'adhan" : '');
  };
  var bruitAppel = function(q){
    return fetch('/api/bruit' + q).then(function(r){ if(!r.ok) throw 0; return r.json(); }).then(bruitPeindre);
  };
  var bruitErreur = function(){ $('bruitMsg').textContent = '❌ La box n\'a pas répondu.'; };
  bruitAppel('').catch(function(){});
  $('bruitOn').onclick = function(){ bruitAppel('?actif=1').catch(bruitErreur); };
  $('bruitOff').onclick = function(){ bruitAppel('?actif=0').catch(bruitErreur); };
  $('bruitVol').onchange = function(){ bruitAppel('?volume=' + this.value).catch(bruitErreur); };

  $('usineBtn').onclick=function(){
    var attendu = $('usineId').textContent.trim();
    var saisi = $('usineConfirm').value.trim();
    if (saisi.toUpperCase() !== attendu.toUpperCase()) {
      $('usineMsg').textContent = "L'identifiant ne correspond pas."; return;
    }
    var b = this; b.disabled = true;
    $('usineMsg').textContent = 'Effacement…';
    fetch('/api/factory_reset', {method:'POST',
      headers:{'Content-Type':'application/json','X-API-Key':window.__jeton},
      body: JSON.stringify({confirm: attendu})})
      .then(function(r){return r.json();})
      .then(function(j){
        $('usineMsg').textContent = j.ok
          ? '✅ Effacé. Le boîtier redémarre : il attend maintenant un appairage Bluetooth.'
          : '❌ ' + (j.error || 'echec');
      })
      .catch(function(){
        // Le boitier redemarre aussitot : la reponse peut ne jamais revenir.
        $('usineMsg').textContent = '✅ Effacé. Le boîtier redémarre.';
      });
  };
</script>
</body></html>
)HTML";

// Helpers to get request body robustly
static String getRequestBody() {
  if (server.hasArg("plain")) return server.arg("plain");
  if (server.args() > 0) return server.arg(0);
  return "";
}

// Helpers to parse simple JSON payload without ArduinoJson
static double parseJsonValue(const String &s, const char *key) {
  int k = s.indexOf(String('"') + String(key) + String('"'));
  if (k < 0) k = s.indexOf(String(key));
  if (k < 0) return NAN;
  int colon = s.indexOf(':', k);
  if (colon < 0) return NAN;
  int start = colon + 1;
  // skip spaces and optional quotes
  while (start < s.length() && (s[start] == ' ' || s[start] == '\"')) start++;
  int end = start;
  while (end < s.length() && ((s[end] >= '0' && s[end] <= '9') || s[end] == '.' || s[end] == '-' || s[end] == '+' || s[end] == 'e' || s[end] == 'E')) end++;
  String num = s.substring(start, end);
  return num.toFloat();
}

static String parseJsonString(const String &s, const char *key) {
  int k = s.indexOf(String('"') + String(key) + String('"'));
  if (k < 0) k = s.indexOf(String(key));
  if (k < 0) return "";
  int colon = s.indexOf(':', k);
  if (colon < 0) return "";
  int q1 = s.indexOf('"', colon + 1);
  if (q1 < 0) return "";
  int q2 = s.indexOf('"', q1 + 1);
  if (q2 < 0) return "";
  return s.substring(q1 + 1, q2);
}

void handleRoot() {
  // Prevent browsers from caching the configuration page so updates appear immediately
  server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
  server.sendHeader("Pragma", "no-cache");
  server.sendHeader("Expires", "0");
  server.send_P(200, "text/html", index_html);
}

void handleSetLocation() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  if (server.method() != HTTP_POST) {
    server.send(405, "text/plain", "Method not allowed");
    return;
  }
  String body = getRequestBody();
  double lat = parseJsonValue(body, "lat");
  double lon = parseJsonValue(body, "lon");
  double acc = parseJsonValue(body, "accuracy");
  unsigned long ts = (unsigned long)parseJsonValue(body, "timestamp");
  if (isnan(lat) || isnan(lon)) {
    server.send(400, "text/plain", "Invalid payload");
    return;
  }
  prefs.begin("adhancfg", false);
  prefs.putString("lat", String(lat, 6));
  prefs.putString("lon", String(lon, 6));
  prefs.putString("acc", String(acc));
  prefs.putULong("ts", ts);
  prefs.end();
  server.send(200, "text/plain", "Position enregistrée");
  Serial.printf("Stored location: %f , %f (acc=%f)\n", lat, lon, acc);
  // [3.0.56] La position decide de l'heure d'ete europeenne : on la relit.
  chargerFuseau();
  if (rtcPresent) scheduleNextPrayerAlarm(5);
}

void handleSetTZ() {
  if (server.method() != HTTP_POST) {
    server.send(405, "text/plain", "Method not allowed");
    return;
  }
  if (!requireApiKey()) return;
  String body = getRequestBody();
  double tz = parseJsonValue(body, "tz_min");
  if (isnan(tz)) {
    server.send(400, "text/plain", "Invalid payload");
    return;
  }
  // L'application pousse un offset INSTANTANE (+60 en hiver, +120 en ete pour
  // la France). On le traduit en offset STANDARD plus une regle, sinon le
  // boitier resterait fige sur la saison du jour de l'appairage - c'est
  // exactement le defaut corrige en 3.0.43.
  int pousse = (int)tz;
  int std; bool dstEu;
  DateTime utcMaint;                  // par defaut 2000-01-01 (RTClib), jamais 1970
  bool dateSure = false;
  if (rtcPresent) {
    utcMaint = rtc.now();
    dateSure = (utcMaint.year() >= 2020 && utcMaint.year() <= 2100);
  }
  if (pousse == 60) {
    std = 60; dstEu = true;                 // CET en hiver
  } else if (pousse == 120 && dateSure && heureEteEurope(utcMaint)) {
    std = 60; dstEu = true;                 // CET en ete
  } else {
    std = pousse; dstEu = false;            // zone a offset fixe (La Reunion...)
  }
  prefs.begin("adhancfg", false);
  prefs.putInt("tz_offset_min", pousse);    // conservee : l'app la relit encore
  prefs.putInt("tz_std_min", std);
  prefs.putBool("tz_dst_eu", dstEu);
  prefs.end();
  chargerFuseau();
  if (rtcPresent) scheduleNextPrayerAlarm(6);
  server.send(200, "text/plain", "Timezone offset saved");
  Serial.printf("Fuseau enregistre : pousse %+d min -> standard %+d min, heure d'ete %s\n",
                pousse, std, dstEu ? "oui" : "non");
}

void handlePlayTest() {
  server.send(200, "text/plain", "Playing test track");
  if (audio.sdOk()) playTrack(1);
}

// HTTP handlers implementing serial commands
void handleSetRTC() {
  if (!requireApiKey()) return;
  if (!rtcPresent) {
    server.send(200, "text/plain", "RTC not present");
    return;
  }
  // __DATE__ / __TIME__ sont l'heure LOCALE de la machine de compilation.
  rtc.adjust(heureUtc(DateTime(F(__DATE__), F(__TIME__))));
  scheduleNextPrayerAlarm(10);
  server.send(200, "text/plain", "RTC set to compile time (converti en UTC)");
}

// Set RTC manually via POST JSON { "date": "YYYY-MM-DD", "time": "HH:MM:SS" }
void handleSetRtcManual() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  if (server.method() != HTTP_POST) {
    server.send(405, "text/plain", "Method not allowed");
    return;
  }
  String body = getRequestBody();
  String dateStr = "";
  String timeStr = "";
  int p = body.indexOf("\"date\"");
  if (p >= 0) {
    int c = body.indexOf(':', p);
    int q1 = body.indexOf('"', c);
    int q2 = body.indexOf('"', q1 + 1);
    if (q1 >= 0 && q2 > q1) dateStr = body.substring(q1 + 1, q2);
  }
  p = body.indexOf("\"time\"");
  if (p >= 0) {
    int c = body.indexOf(':', p);
    int q1 = body.indexOf('"', c);
    int q2 = body.indexOf('"', q1 + 1);
    if (q1 >= 0 && q2 > q1) timeStr = body.substring(q1 + 1, q2);
  }
  if (dateStr.length() == 0) {
    server.send(400, "text/plain", "Missing date");
    return;
  }
  // parse date YYYY-MM-DD
  if (dateStr.length() < 10) {
    server.send(400, "text/plain", "Invalid date format");
    return;
  }
  int y = dateStr.substring(0, 4).toInt();
  int m = dateStr.substring(5, 7).toInt();
  int d = dateStr.substring(8, 10).toInt();
  int hh = 0, mm = 0, ss = 0;
  if (timeStr.length() >= 5) {  // HH:MM or HH:MM:SS
    hh = timeStr.substring(0, 2).toInt();
    mm = timeStr.substring(3, 5).toInt();
    if (timeStr.length() >= 8) ss = timeStr.substring(6, 8).toInt();
  }
  if (!rtcPresent) {
    server.send(500, "text/plain", "RTC not present");
    return;
  }
  DateTime dt;
  try {
    dt = DateTime(y, m, d, hh, mm, ss);
  } catch (...) {
    server.send(400, "text/plain", "Invalid date/time");
    return;
  }
  // L'APPLICATION ENVOIE DE L'HEURE LOCALE — celle que l'usager voit sur son
  // telephone. Jusqu'a la 3.0.42 le RTC etait local et on l'ecrivait telle
  // quelle ; depuis la 3.0.43 il porte de l'UTC, donc il FAUT convertir.
  // Sans cette conversion la carte avance du fuseau entier a chaque appel de
  // l'appli, et l'ecart se voit tout de suite : constate sur carte le
  // 22/09/2026, RTC a 21:01 alors que l'UTC reel etait 19:01.
  DateTime utc = heureUtc(dt);
  // [SAUT 3.0.60] Heure deja sure (NTP) et ecart sous 30 s : on ne touche ni a
  // la RTC ni a l'alarme. L'appli renvoyait l'heure a chaque ouverture et
  // toutes les 10 min ; recue dans les secondes autour d'une priere, elle la
  // faisait sauter. Protege aussi les telephones restes sur une ancienne appli.
  if (_timeTrusted) {
    const int32_t ecart = (int32_t)(utc.unixtime() - rtc.now().unixtime());
    if (ecart > -30 && ecart < 30) {
      char ok[80];
      snprintf(ok, sizeof(ok), "RTC deja a l'heure (ecart %ld s) : inchangee", (long)ecart);
      server.send(200, "text/plain", String(ok));
      return;
    }
  }
  rtc.adjust(utc);
  scheduleNextPrayerAlarm(1);
  char buf[96];
  snprintf(buf, sizeof(buf), "RTC regle : %04d-%02d-%02d %02d:%02d:%02d locale -> %02u:%02u:%02u UTC",
           y, m, d, hh, mm, ss, utc.hour(), utc.minute(), utc.second());
  server.send(200, "text/plain", String(buf));
  Serial.println(buf);
}

void handleSetAlarmTest() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  if (!rtcPresent) {
    server.send(200, "text/plain", "RTC not present");
    return;
  }
  DateTime now = localNow();
  int mm = (now.minute() + 1) % 60;
  int hh = now.hour() + (now.minute() == 59 ? 1 : 0);
  scheduledPrayerIndex = 1;
  scheduledPrayerTime = DateTime(now.year(), now.month(), now.day(), hh % 24, mm, 0);
  g_alarmeTest = true;
  { DateTime _u = heureUtc(scheduledPrayerTime); rtcSetAlarmDaily(_u.hour(), _u.minute()); }

  // Clear last trigger NVS to ensure the test alarm fires
  prefs.begin("adhancfg", false);
  prefs.putInt("last_trig_idx", 0);
  prefs.putInt("last_trig_day", 0);
  prefs.putInt("last_trig_mon", 0);
  prefs.putInt("last_trig_yr", 0);
  prefs.end();

  char buf[64];
  snprintf(buf, sizeof(buf), "Test alarm set for %02d:%02d", hh % 24, mm);
  server.send(200, "text/plain", buf);
}

void handleCancelAlarms() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  rtcDisableAlarms();
  server.send(200, "text/plain", "Alarmes RTC desactivees");
}

void handleShowNextAlarm() {
  if (scheduledPrayerIndex > 0) {
    char buf[128];
    snprintf(buf, sizeof(buf), "%d|%04u-%02u-%02u %02d:%02d", scheduledPrayerIndex, scheduledPrayerTime.year(), scheduledPrayerTime.month(), scheduledPrayerTime.day(), scheduledPrayerTime.hour(), scheduledPrayerTime.minute());
    server.send(200, "text/plain", buf);
  } else {
    server.send(200, "text/plain", "none");
  }
}

void handleShowLoc() {
  double lat, lon, acc;
  if (loadStoredLocation(lat, lon, acc)) {
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"lat\":%.6f,\"lon\":%.6f,\"acc\":%.1f}", lat, lon, acc);
    server.send(200, "application/json", String(buf));
  } else {
    server.send(200, "application/json", "{}");
  }
}

void handleShowTime() {
  if (!rtcPresent) {
    server.send(200, "text/plain", "RTC not present");
    return;
  }
  DateTime now = localNow();
  char buf[64];
  snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u", now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second());
  server.send(200, "text/plain", buf);
}

void handlePlayTrack() {
  String t = server.arg("track");
  int track = t.length() ? t.toInt() : 1;

  if (!audio.sdOk()) {
    server.send(503, "text/plain", "SD non disponible");
    return;
  }
  String v = server.arg("volume");
  if (v.length()) audio.volume(constrain(v.toInt(), 0, 30));
  Serial.printf("Playing track %d\n", track);
  playTrack(track);
  server.send(200, "text/plain", "Playing");
}

void handleStopPlay() {
  stopPlay("application");
  server.send(200, "text/plain", "Stopped");
}

// Set volume via POST JSON {"vol":number}
void handleSetVolume() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  if (server.method() != HTTP_POST) {
    server.send(405, "text/plain", "Method not allowed");
    return;
  }
  String body = getRequestBody();
  double v = parseJsonValue(body, "vol");
  if (isnan(v)) {
    server.send(400, "text/plain", "Invalid payload");
    return;
  }
  int vol = (int)round(v);
  if (vol < 0) vol = 0;
  if (vol > 30) vol = 30;
  if (audio.estBruit()) {            // [BRUIT BLANC] on regle ce qu'on entend, pas l'adhan
    g_bruitVol = vol;
    audio.volumeBruit(vol);
    prefs.begin("adhancfg", false);
    prefs.putInt("bruit_vol", vol);
    prefs.end();
    server.send(200, "text/plain", "OK");
    return;
  }
  prefs.begin("adhancfg", false);
  prefs.putInt("volume", vol);
  prefs.end();
  audio.volume(vol);
  server.send(200, "text/plain", "OK");
  Serial.printf("Volume set to %d via HTTP\n", vol);
}

// Return stored volume as JSON {"vol":N}
void handleGetVolume() {
  prefs.begin("adhancfg", true);
  int vol = prefs.getInt("volume", 20);
  prefs.end();
  if (audio.estBruit()) vol = g_bruitVol;   // [BRUIT BLANC]
  char buf[64];
  snprintf(buf, sizeof(buf), "{\"vol\":%d}", vol);
  server.send(200, "application/json", String(buf));
}

// Set brightness via POST JSON {"bright":number}
void handleSetBrightness() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  if (server.method() != HTTP_POST) {
    server.send(405, "text/plain", "Method not allowed");
    return;
  }
  String body = getRequestBody();
  double b = parseJsonValue(body, "bright");
  if (isnan(b)) {
    server.send(400, "text/plain", "Invalid payload");
    return;
  }
  int bright = (int)round(b);
  if (bright < 0) bright = 0;
  if (bright > 100) bright = 100;
  ledBrightness = bright;
  prefs.begin("adhancfg", false);
  prefs.putInt("brightness", bright);
  prefs.end();
  server.send(200, "text/plain", "OK");
  Serial.printf("Brightness set to %d%% via HTTP\n", bright);
}

// Return stored brightness as JSON {"bright":N}
void handleGetBrightness() {
  prefs.begin("adhancfg", true);
  int bright = prefs.getInt("brightness", 50);
  prefs.end();
  char buf[64];
  snprintf(buf, sizeof(buf), "{\"bright\":%d}", bright);
  server.send(200, "application/json", String(buf));
}

// ===== API Handlers for Flutter App (JSON wrappers) =====

// Set LED scenario via POST JSON {"scenario": number}
void handleSetLedScenario() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  if (server.method() != HTTP_POST) {
    server.send(405, "text/plain", "Method not allowed");
    return;
  }
  String body = getRequestBody();
  double sc = parseJsonValue(body, "scenario");
  if (isnan(sc)) {
    server.send(400, "text/plain", "Invalid payload");
    return;
  }
  int scenario = (int)round(sc);
  if (scenario < 0 || scenario >= TOTAL_SCENES) {
    server.send(400, "text/plain", "Invalid scenario");
    return;
  }

  ledScenario = scenario;
  ledCustomActive = false;  // un scénario prime sur la couleur libre
  if (ledScenario == 0) {
    setLedDuty(0);
    if (useAddressableLEDs) stripSetAll(0, 0, 0);
  } else {
    setLedDuty(128);
  }

  prefs.begin("adhancfg", false);
  prefs.putInt("led_scenario", ledScenario);
  prefs.putBool("led_custom", false);
  prefs.end();

  Serial.printf("LED scenario set to %d via API\n", scenario);
  server.send(200, "application/json", String("{\"scenario\":") + scenario + "}");
}

// Couleur RGB libre : POST JSON {"r":0-255,"g":0-255,"b":0-255}
void handleSetLedRgb() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  if (server.method() != HTTP_POST) {
    server.send(405, "text/plain", "Method not allowed");
    return;
  }
  String body = getRequestBody();
  double dr = parseJsonValue(body, "r");
  double dg = parseJsonValue(body, "g");
  double db = parseJsonValue(body, "b");
  if (isnan(dr) || isnan(dg) || isnan(db)) {
    server.send(400, "text/plain", "Invalid payload");
    return;
  }
  ledCustomR = (uint8_t)constrain((int)round(dr), 0, 255);
  ledCustomG = (uint8_t)constrain((int)round(dg), 0, 255);
  ledCustomB = (uint8_t)constrain((int)round(db), 0, 255);
  ledCustomActive = true;
  if (ledScenario == 0) ledScenario = 1;  // sort de l'état éteint
  // [V2] On NE rend PAS et on n'ecrit PAS la NVS ici : la roue chromatique
  // envoie des dizaines de POST/s. Deux chemins de rendu concurrents (ici +
  // la boucle) + les ecritures flash bloquantes provoquaient des flashs blancs
  // WS2812. Un seul chemin de rendu (loop 50Hz) et sauvegarde differee.
  _ledDirty = true;
  _ledDirtyAt = millis();
  server.send(200, "application/json",
              String("{\"r\":") + ledCustomR + ",\"g\":" + ledCustomG + ",\"b\":" + ledCustomB + "}");
}

// LED test handler: starts a short blink for 5 seconds and returns status
void handleLedTest() {
  // start blinking for 5 seconds
  if (ledTestUntil == 0) {
    prevLedScenario = ledScenario;
  }
  ledScenario = 2;  // blink
  ledTestUntil = millis() + 5000UL;
  server.send(200, "text/plain", "LED test started for 5s");
  Serial.println("LED test triggered via HTTP");
}

// Set LED scenario via query ?scene=N
void handleSetLed() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  String s = server.arg("scene");
  if (s.length() == 0) {
    server.send(400, "text/plain", "Missing scene");
    return;
  }
  int sc = s.toInt();
  if (sc < 0 || sc >= TOTAL_SCENES) {
    server.send(400, "text/plain", "Invalid scene");
    return;
  }
  ledScenario = sc;
  if (ledScenario == 0) {
    setLedDuty(0);
    if (useAddressableLEDs) stripSetAll(0, 0, 0);
  } else {
    setLedDuty(128);
  }
  // If this is a preview (preview=1) do not persist the choice to prefs
  String pv = server.arg("preview");
  bool isPreview = (pv == "1" || pv.equalsIgnoreCase("true"));
  if (!isPreview) {
    prefs.begin("adhancfg", false);
    prefs.putInt("led_scenario", ledScenario);
    prefs.end();
  }
  Serial.printf("LED scenario set via HTTP: %d (preview=%d)\n", ledScenario, isPreview ? 1 : 0);
  server.send(200, "text/plain", String("OK: ") + ledScenario + (isPreview ? " (preview)" : ""));
}

// Turn off LEDs
void handleLedOff() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  ledScenario = 0;
  setLedDuty(0);
  if (useAddressableLEDs) stripSetAll(0, 0, 0);
  if (useAddressableLEDs) clearStrip();
  prefs.begin("adhancfg", false);
  prefs.putInt("led_scenario", ledScenario);
  prefs.end();
  Serial.println("LEDs turned off via HTTP");
  server.send(200, "text/plain", "LEDs off");
}

// Return current RTC time as plain text (YYYY-MM-DD HH:MM:SS) and tz offset if set
void handleGetRTC() {
  Serial.println("HTTP GET /rtc_time -> handleGetRTC called");
  if (!rtcPresent) {
    Serial.println("handleGetRTC: RTC not present");
    server.send(200, "text/plain", "RTC not present");
    return;
  }
  DateTime utc = rtc.now();
  DateTime now = heureLocale(utc);
  int off = offsetLocalMin(utc);
  char buf[160];
  snprintf(buf, sizeof(buf),
           "%04u-%02u-%02u %02u:%02u:%02u (UTC%+d:%02d, %s) | UTC %04u-%02u-%02u %02u:%02u:%02u",
           now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second(),
           off / 60, abs(off) % 60,
           heureEteActive(utc) ? "heure d'ete" : "heure d'hiver",
           utc.year(), utc.month(), utc.day(), utc.hour(), utc.minute(), utc.second());
  String out = String(buf);
  Serial.printf("handleGetRTC: returning '%s'\n", out.c_str());
  server.send(200, "text/plain", out);
}

// forward declaration so it can be registered earlier
void handlePrayerTimes();

// Try to fetch location from ip-api.com and store in prefs. Returns true on success.


// Handler to connect to WiFi (POST JSON {"ssid":"...","pass":"..."})
// Returns 202 immediately — loop() drives the actual connection.
// Poll GET /api/wifi/status to track progress.
void handleConnectWifi() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  if (server.method() != HTTP_POST) {
    server.send(405, "text/plain", "Method not allowed");
    return;
  }
  // Pas d'auth sur cet endpoint : accessible uniquement en étant sur le réseau AP/local
  String body = getRequestBody();
  // Do not log body — contains WiFi password

  String ssid = "", pass = "";
  int i1 = body.indexOf("ssid");
  int i2 = body.indexOf("pass");
  auto extractVal = [&](int keyPos, String &out) {
    if (keyPos < 0) return;
    int colon = body.indexOf(':', keyPos);
    if (colon < 0) return;
    int fq = body.indexOf('"', colon);
    if (fq >= 0) {
      int sq = body.indexOf('"', fq + 1);
      if (sq > fq) out = body.substring(fq + 1, sq);
    } else {
      int endp = body.indexOf(',', colon);
      if (endp < 0) endp = body.indexOf('}', colon);
      if (endp > colon) {
        out = body.substring(colon + 1, endp);
        out.trim();
      }
    }
  };
  extractVal(i1, ssid);
  extractVal(i2, pass);

  Serial.printf("Parsed SSID='%s' PASS len=%u\n", ssid.c_str(), (unsigned)pass.length());
  if (ssid.length() == 0) {
    server.send(400, "text/plain", "Missing SSID");
    return;
  }

  // If already connected to the same SSID, return OK immediately
  if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == ssid) {
    server.send(200, "application/json",
                "{\"status\":\"connected\",\"ip\":\"" + WiFi.localIP().toString() + "\",\"ssid\":\"" + ssid + "\"}");
    return;
  }

  // Queue the async connect
  wifiConnectSSID = ssid;
  wifiConnectPass = pass;
  wifiConnectState = WCS_CONNECTING;
  wifiConnectStart = millis();

  WiFi.disconnect(true);
  delay(100);
  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid.c_str(), pass.c_str());
  Serial.printf("Async WiFi connect started for '%s'\n", ssid.c_str());

  server.send(202, "application/json", "{\"status\":\"connecting\"}");
}

// GET /api/wifi/status — returns current WiFi state for app polling
void handleWifiStatus() {
  String status;
  String ip = "";
  String ssid = "";
  switch (wifiConnectState) {
    case WCS_CONNECTING: status = "connecting"; break;
    case WCS_CONNECTED:
      status = "connected";
      ip = WiFi.localIP().toString();
      ssid = WiFi.SSID();
      break;
    case WCS_FAILED: status = "failed"; break;
    default:
      if (WiFi.status() == WL_CONNECTED) {
        status = "connected";
        ip = WiFi.localIP().toString();
        ssid = WiFi.SSID();
      } else status = "idle";
  }
  char buf[256];
  snprintf(buf, sizeof(buf),
           "{\"status\":\"%s\",\"ip\":\"%s\",\"ssid\":\"%s\"}",
           status.c_str(), ip.c_str(), ssid.c_str());
  server.send(200, "application/json", buf);
}

// Scan for nearby WiFi networks and return JSON array
void handleScanWifi() {
  if (server.method() != HTTP_GET) {
    server.send(405, "text/plain", "Method not allowed");
    return;
  }
  int n = WiFi.scanNetworks();
  String out = "[";
  for (int i = 0; i < n; i++) {
    String ss = WiFi.SSID(i);
    int rssi = WiFi.RSSI(i);
    int enc = (int)WiFi.encryptionType(i);
    // escape quotes in SSID
    ss.replace("\"", "\\\"");
    out += "{\"ssid\":\"" + ss + "\",\"rssi\":" + String(rssi) + ",\"secure\":" + String(enc != WIFI_AUTH_OPEN ? 1 : 0) + "}";
    if (i < n - 1) out += ",";
  }
  out += "]";
  server.send(200, "application/json", out);
}

#ifdef UPDATE_SIGN
#include <Updater_Signing.h>
// [SECU] Cle PUBLIQUE ECDSA P-256 pour verifier la signature des OTA. La cle
// PRIVEE (keys/ota_private.pem) reste hors repo et sert a signer (sign_firmware.py).
// Un firmware non signe par cette cle est REFUSE -> impossible de flasher a
// distance un binaire malveillant, meme en possession du token.
static const char OTA_PUBLIC_KEY[] = R"KEY(-----BEGIN PUBLIC KEY-----
MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEe2grqFMJBQNxxMJ5r2v9f6GM1TZp
vZhqqmANmLvW36L72tuB1dDT/1G5mxqn2Rk6n3dz2bCL7oeN+60HAfbmHQ==
-----END PUBLIC KEY-----
)KEY";
static UpdaterECDSAVerifier *_otaVerifier = nullptr;
#endif

// OTA update via HTTP multipart upload (POST /ota/upload)
void handleOtaUpload() {
  // Verify authorization at the start of the upload to prevent writing unauthorized chunks
  bool auth = true;
  if (_apiToken.length() > 0 && !apRunning) {
    String key = server.header("X-API-Key");
    if (key.length() == 0) {
      key = server.arg("token");
    }
    if (key != _apiToken) {
      auth = false;
    }
  }

  if (!auth) {
    return;
  }

  HTTPUpload &upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    size_t total = (size_t)server.arg("size").toInt();  // taille du .bin signe (firmware+512)
    Serial.printf("OTA upload start: %s (size=%u)\n", upload.filename.c_str(), (unsigned)total);
#ifdef UPDATE_SIGN
    // [SECU] Verification de signature obligatoire. Il faut connaitre la taille
    // exacte (?size=) pour separer firmware et trailer de signature.
    if (total == 0) { Serial.println("OTA REFUSE : ?size= manquant (requis pour la verif de signature)"); return; }
    if (!_otaVerifier) _otaVerifier = new UpdaterECDSAVerifier((const uint8_t *)OTA_PUBLIC_KEY, sizeof(OTA_PUBLIC_KEY), HASH_SHA256);
    Update.installSignature(_otaVerifier);
    if (!Update.begin(total)) { Update.printError(Serial); }
#else
    if (!Update.begin(total ? total : UPDATE_SIZE_UNKNOWN)) { Update.printError(Serial); }
#endif
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (Update.end(true)) {
      Serial.printf("OTA success: %u bytes written\n", upload.totalSize);
    } else {
      Update.printError(Serial);
    }
  }
}

void handleUpdatePage() {
  String html = R"HTML(
<!DOCTYPE html>
<html>
<head>
  <meta charset="utf-8">
  <title>Mise à jour AdhanBox</title>
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <style>
    body { font-family: sans-serif; background: #121212; color: #e0e0e0; text-align: center; padding: 30px; margin: 0; }
    .card { background: #1e1e1e; max-width: 400px; margin: 50px auto; padding: 30px; border-radius: 12px; border: 1px solid #333; box-shadow: 0 4px 12px rgba(0,0,0,0.5); }
    h2 { color: #059669; margin-top: 0; }
    p { font-size: 14px; color: #a0a0a0; line-height: 1.5; }
    input[type=file], input[type=text], input[type=submit] { display: block; width: 100%; margin: 15px 0; padding: 12px; box-sizing: border-box; border-radius: 8px; font-size: 14px; }
    input[type=text] { background: #2a2a2a; border: 1px solid #444; color: #fff; }
    input[type=file] { background: #1a1a1a; border: 1px dashed #555; color: #ccc; cursor: pointer; }
    input[type=submit] { background: #059669; border: none; color: #fff; font-weight: bold; cursor: pointer; transition: background 0.2s; }
    input[type=submit]:hover { background: #047857; }
    .footer { font-size: 11px; color: #555; margin-top: 20px; }
  </style>
</head>
<body>
  <div class="card">
    <h2>Mise à jour Firmware</h2>
    <p>Sélectionnez le fichier <code>adhanbox.ino.bin</code> compilé pour mettre à jour le logiciel de l'AdhanBox.</p>
    <form method="POST" action="/ota/upload" enctype="multipart/form-data" id="upForm">
      <input type="text" name="token" id="tokenField" placeholder="Clé d'API (Token)">
      <input type="file" name="update" accept=".bin" required>
      <input type="submit" value="Démarrer la mise à jour">
    </form>
    <div class="footer">AdhanBox OTA Manager</div>
    <script>
      fetch('/api/device/info')
        .then(r => r.json())
        .then(j => {
          if (j.token) {
            document.getElementById('tokenField').value = j.token;
          }
        }).catch(() => {});
      
      document.getElementById('upForm').onsubmit = function() {
        var t = document.getElementById('tokenField').value;
        this.action = '/ota/upload?token=' + encodeURIComponent(t);
      };
    </script>
  </div>
</body>
</html>
)HTML";
  server.send(200, "text/html", html);
}

void handleOtaUploadComplete() {
  if (!requireApiKey()) { return; }
  if (Update.hasError()) {
    server.send(500, "application/json", "{\"ok\":false,\"error\":\"Update failed\"}");
  } else {
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"Firmware updated — rebooting\"}");
    delay(2000);
    ESP.restart();
  }
}

// GET /api/firmware/version
void handleFirmwareVersion() {
  server.send(200, "application/json",
              "{\"version\":\"3.0.63\",\"hardware\":\"v3\",\"build\":\"" __DATE__ " " __TIME__ "\"}");
}

// Returns true if the request carries the correct API key (or if token not yet set).
// Sends 401 and returns false if check fails. Call at the start of any mutating handler.
bool requireApiKey() {
  // [CREPITEMENT] memorise la requete en cours : server.uri() est efface a la
  // fin du traitement, apres coup on ne saurait plus laquelle a bloque.
  strncpy(g_blocage.uriEnCours, server.uri().c_str(), sizeof(g_blocage.uriEnCours) - 1);
  g_blocage.uriEnCours[sizeof(g_blocage.uriEnCours) - 1] = 0;
  if (_apiToken.length() == 0) return true;  // not yet initialized
  if (apRunning) return true;                // AP mode: réseau isolé, pas d'auth nécessaire
  String key = server.header("X-API-Key");
  if (key.length() == 0) {
    key = server.arg("token");
  }
  if (key == _apiToken) return true;
  server.send(401, "application/json", "{\"error\":\"Unauthorized — missing or invalid X-API-Key\"}");
  return false;
}

// [ETAT REEL] GET /api/led/status — etat LED complet lu par l'app.
// Absent de la V3 jusqu'ici : l'appel echouait, l'ecran Lumiere retombait sur
// son etat par defaut et affichait les LED ETEINTES quoi qu'elles fassent
// reellement. Toute commande partait alors d'un etat faux. Present en V2
// depuis 2.3.19.
void handleLedStatus() {
  char buf[160];
  bool on = ledCustomActive || (ledScenario != 0);
  snprintf(buf, sizeof(buf),
           "{\"on\":%s,\"scenario\":%d,\"brightness\":%d,\"custom\":%s,\"r\":%d,\"g\":%d,\"b\":%d}",
           on ? "true" : "false", ledScenario, ledBrightness,
           ledCustomActive ? "true" : "false",
           (int)ledCustomR, (int)ledCustomG, (int)ledCustomB);
  server.send(200, "application/json", String(buf));
}

// [PLAYER] GET /api/audio/status — etat de lecture pour la barre "en cours"
// de l'app. Absent de la V3 jusqu'ici (classe audio heritee d'une V2 anterieure
// aux fonctions de lecteur) : l'app n'affichait donc rien pendant la lecture.
void handleAudioStatus() {
  prefs.begin("adhancfg", true);
  int vol = prefs.getInt("volume", 20);
  prefs.end();
  char buf[256];
  snprintf(buf, sizeof(buf),
           "{\"playing\":%s,\"paused\":%s,\"source\":\"%s\",\"file\":\"%s\",\"pos\":%lu,\"size\":%lu,\"volume\":%d}",
           // [BRUIT BLANC] jamais annonce comme une lecture : a son arret, l'app
           // croirait une sourate finie et enchainerait la suivante.
           ((isPlaying && audio.isRunning() && !audio.estBruit()) || g_enchainement) ? "true" : "false",
           audio.isPaused() ? "true" : "false",
           audio.isStream() ? "flux" : "sd",
           audio.currentPath(),
           (unsigned long)audio.posBytes(),
           (unsigned long)audio.sizeBytes(),
           vol);
  server.send(200, "application/json", String(buf));
}

void handleAudioPause() {
  audio.pause();
  server.send(200, "application/json", "{\"ok\":true,\"paused\":true}");
}

void handleAudioResume() {
  audio.resume();
  server.send(200, "application/json", "{\"ok\":true,\"paused\":false}");
}

// GET /api/device/info — unauthenticated bootstrap endpoint.
// Returns the API token so the companion app can pair on first connection.
// Identifiant materiel unique et stable, derive de la MAC gravee en eFuse.
// Permet a l'app compagnon de reconnaitre le MEME boitier apres un changement
// d'IP (bail DHCP renouvele, redemarrage de la box internet), au lieu d'en
// creer un doublon fantome dans la liste des appareils.
static String deviceIdHex() {
  char id[13];
  snprintf(id, sizeof(id), "%012llX", (unsigned long long)ESP.getEfuseMac());
  return String(id);
}

// [MOSQUEE] « adhanbox/adhan/trigger » -> « adhanbox/<device_id>/adhan/trigger ».
// Les 8 premiers caracteres du sujet sont « adhanbox », qu'on remplace par
// « adhanbox/<id> » : chaque carte a donc ses propres sujets, et deux boites
// branchees au meme broker ne s'entendent plus.
// En MINUSCULES, et c'est essentiel : les sujets MQTT sont sensibles a la casse.
// deviceIdHex() rend du %012llX, donc « B0937AF61B44 », alors que la page web et
// le QR de l'affiche travaillent en minuscules. La boite se serait abonnee a
// adhanbox/B09.../adhan/trigger pendant que les telephones publiaient sur
// adhanbox/b09.../adhan/trigger : rien n'aurait jamais repondu, sans une seule
// erreur nulle part. On ne touche pas a deviceIdHex() lui-meme : l'application
// compare cet identifiant pour retrouver la boite quand son IP change, et toutes
// les boites deja appairees en gardent la forme majuscule.
static String deviceIdMqtt() {
  String id = deviceIdHex();
  id.toLowerCase();
  return id;
}

static String topicPour(const char *sujet) {
  return "adhanbox/" + deviceIdMqtt() + String(sujet + 8);
}

void handleDeviceInfo() {
  // [SECU] Le token (et ota_pass) ne sont exposes QUE pendant la fenetre
  // d'appairage : mode AP, ou dans les 10 min apres le boot, ou si l'appelant
  // presente deja un token valide. En service normal (device up > 10 min), le
  // token n'est plus lisible sur le LAN -> un appareil tiers ne peut plus le
  // recuperer pour contourner l'auth. L'app le cache lors du 1er appairage.
  String key = server.header("X-API-Key");
  if (key.length() == 0) key = server.arg("token");
  bool hasValidToken = (_apiToken.length() > 0 && key == _apiToken);
  bool pairingWindow = apRunning || (millis() < 10UL * 60UL * 1000UL);
  char buf[512];
  if (pairingWindow || hasValidToken) {
    snprintf(buf, sizeof(buf),
             "{\"version\":\"3.0.63\",\"hardware\":\"v3\",\"hostname\":\"%s\",\"device_id\":\"%s\",\"token\":\"%s\",\"ota_pass\":\"%s\"}",
             OTA_HOSTNAME, deviceIdHex().c_str(), _apiToken.c_str(), _otaPass.c_str());
  } else {
    snprintf(buf, sizeof(buf),
             "{\"version\":\"3.0.63\",\"hardware\":\"v3\",\"hostname\":\"%s\",\"device_id\":\"%s\",\"paired\":true}",
             OTA_HOSTNAME, deviceIdHex().c_str());
  }
  server.send(200, "application/json", buf);
}

// Configure ArduinoOTA (called once WiFi is connected)
void setupOTA() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(_otaPass.c_str());
  ArduinoOTA.onStart([]() {
    Serial.println("ArduinoOTA start");
    // Turn LEDs orange during OTA
    if (useAddressableLEDs) stripSetAll(255, 60, 0);
  });
  ArduinoOTA.onEnd([]() {
    Serial.println("\nArduinoOTA end");
    if (useAddressableLEDs) stripSetAll(0, 255, 0);
  });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    Serial.printf("OTA: %u%%\r", progress * 100 / total);
  });
  ArduinoOTA.onError([](ota_error_t error) {
    Serial.printf("OTA Error[%u]\n", error);
    if (useAddressableLEDs) stripSetAll(255, 0, 0);
  });
  ArduinoOTA.begin();
  Serial.println("ArduinoOTA ready (hostname: adhanbox, use IDE or espota.py)");
}

// Helper function: add offset (in minutes) to time string "HH:MM"
// Returns adjusted time, handling day wraparound
String addMinutesToTime(String timeStr, int offsetMinutes) {
  if (timeStr.length() < 5) return timeStr;  // Invalid format

  int h = timeStr.substring(0, 2).toInt();
  int m = timeStr.substring(3, 5).toInt();

  int totalMinutes = h * 60 + m + offsetMinutes;

  // Handle day wraparound
  while (totalMinutes < 0) totalMinutes += 1440;
  while (totalMinutes >= 1440) totalMinutes -= 1440;

  h = totalMinutes / 60;
  m = totalMinutes % 60;

  char buffer[6];
  sprintf(buffer, "%02d:%02d", h, m);
  return String(buffer);
}

// GET /api/mawaqit/offsets - Return current offsets
void handleMawaqitGetOffsets() {
  prefs.begin("adhancfg", true);
  int fajrOff = prefs.getInt("mq_off_fajr", 0);
  int sunriseOff = prefs.getInt("mq_off_sunrise", 0);
  int dhuhrOff = prefs.getInt("mq_off_dhuhr", 0);
  int asrOff = prefs.getInt("mq_off_asr", 0);
  int maghribOff = prefs.getInt("mq_off_maghrib", 0);
  int ishaOff = prefs.getInt("mq_off_isha", 0);
  prefs.end();

  String json = "{";
  json += "\"fajr\":" + String(fajrOff) + ",";
  json += "\"sunrise\":" + String(sunriseOff) + ",";
  json += "\"dhuhr\":" + String(dhuhrOff) + ",";
  json += "\"asr\":" + String(asrOff) + ",";
  json += "\"maghrib\":" + String(maghribOff) + ",";
  json += "\"isha\":" + String(ishaOff);
  json += "}";

  server.send(200, "application/json", json);
}

// POST /api/mawaqit/offsets - Set time offsets (in minutes) for each prayer
// Body: {"fajr":-5, "sunrise":0, "dhuhr":2, "asr":0, "maghrib":3, "isha":5}
void handleMawaqitSetOffsets() {
  if (server.method() != HTTP_POST) {
    server.send(405, "application/json", "{\"error\":\"Method not allowed\"}");
    return;
  }

  String body = getRequestBody();
  Serial.print("/api/mawaqit/offsets body: ");
  Serial.println(body);

  // Simple JSON parsing for integers
  auto extractJsonInt = [&](const String &src, const char *key) -> int {
    int k = src.indexOf(String("\"") + key + "\"");
    if (k < 0) return 0;
    int colon = src.indexOf(':', k);
    if (colon < 0) return 0;
    int numStart = colon + 1;
    while (numStart < src.length() && (src.charAt(numStart) == ' ' || src.charAt(numStart) == '\t')) numStart++;
    int numEnd = numStart;
    if (src.charAt(numStart) == '-') numEnd++;
    while (numEnd < src.length() && isDigit(src.charAt(numEnd))) numEnd++;
    if (numEnd <= numStart) return 0;
    return src.substring(numStart, numEnd).toInt();
  };

  int fajrOff = extractJsonInt(body, "fajr");
  int sunriseOff = extractJsonInt(body, "sunrise");
  int dhuhrOff = extractJsonInt(body, "dhuhr");
  int asrOff = extractJsonInt(body, "asr");
  int maghribOff = extractJsonInt(body, "maghrib");
  int ishaOff = extractJsonInt(body, "isha");

  // Limit offsets to ±30 minutes
  fajrOff = constrain(fajrOff, -30, 30);
  sunriseOff = constrain(sunriseOff, -30, 30);
  dhuhrOff = constrain(dhuhrOff, -30, 30);
  asrOff = constrain(asrOff, -30, 30);
  maghribOff = constrain(maghribOff, -30, 30);
  ishaOff = constrain(ishaOff, -30, 30);

  // Read old offsets and stored mawaqit times to re-adjust if needed
  prefs.begin("adhancfg", true);
  int oldOffsets[6] = {
    prefs.getInt("mq_off_fajr", 0),
    prefs.getInt("mq_off_sunrise", 0),
    prefs.getInt("mq_off_dhuhr", 0),
    prefs.getInt("mq_off_asr", 0),
    prefs.getInt("mq_off_maghrib", 0),
    prefs.getInt("mq_off_isha", 0)
  };
  const char *mqKeys[6] = { "mq_fajr", "mq_sunrise", "mq_dhuhr", "mq_asr", "mq_maghrib", "mq_isha" };
  String mqTimes[6];
  for (int i = 0; i < 6; i++) mqTimes[i] = prefs.getString(mqKeys[i], "");
  prefs.end();

  int newOffsets[6] = { fajrOff, sunriseOff, dhuhrOff, asrOff, maghribOff, ishaOff };

  // Save new offsets
  prefs.begin("adhancfg", false);
  prefs.putInt("mq_off_fajr", fajrOff);
  prefs.putInt("mq_off_sunrise", sunriseOff);
  prefs.putInt("mq_off_dhuhr", dhuhrOff);
  prefs.putInt("mq_off_asr", asrOff);
  prefs.putInt("mq_off_maghrib", maghribOff);
  prefs.putInt("mq_off_isha", ishaOff);

  // Re-adjust stored Mawaqit times: reverse old offsets, apply new ones
  for (int i = 0; i < 6; i++) {
    if (mqTimes[i].length() >= 5 && (oldOffsets[i] != newOffsets[i])) {
      String raw = addMinutesToTime(mqTimes[i], -oldOffsets[i]);  // undo old
      String adjusted = addMinutesToTime(raw, newOffsets[i]);     // apply new
      prefs.putString(mqKeys[i], adjusted);
      Serial.printf("  Re-adjusted %s: %s -> %s (old=%+d, new=%+d)\n", mqKeys[i], mqTimes[i].c_str(), adjusted.c_str(), oldOffsets[i], newOffsets[i]);
    }
  }
  prefs.end();

  Serial.printf("Offsets saved: Fajr=%d Sunrise=%d Dhuhr=%d Asr=%d Maghrib=%d Isha=%d\n",
                fajrOff, sunriseOff, dhuhrOff, asrOff, maghribOff, ishaOff);

  // Reschedule alarm with new offsets
  if (rtcPresent) scheduleNextPrayerAlarm(8);

  server.send(200, "application/json", "{\"ok\":true}");
}

// Configure selected mosque for Mawaqit from app
// Expected body JSON: {"mosque_uuid":"...", "name":"...", "city":"...", "lat":..., "lon":...}
void handleMawaqitConfig() {
  if (server.method() != HTTP_POST) {
    server.send(405, "application/json", "{\"error\":\"Method not allowed\"}");
    return;
  }
  if (!requireApiKey()) return;

  String body = getRequestBody();
  Serial.print("/api/mawaqit/config body: ");
  Serial.println(body);

  String uuid = parseJsonString(body, "mosque_uuid");
  if (uuid.length() == 0) uuid = parseJsonString(body, "uuid");
  String slug = parseJsonString(body, "slug");
  String name = parseJsonString(body, "name");
  String city = parseJsonString(body, "city");

  if (uuid.length() == 0) {
    server.send(400, "application/json", "{\"error\":\"Missing mosque_uuid\"}");
    return;
  }

  prefs.begin("adhancfg", false);
  prefs.putString("mq_uuid", uuid);
  prefs.putString("mq_slug", slug);
  prefs.putString("mq_name", name);
  prefs.putString("mq_city", city);
  prefs.putULong("mq_ts", millis());
  prefs.end();

  Serial.printf("Mawaqit mosque saved uuid=%s slug=%s name=%s city=%s\n", uuid.c_str(), slug.c_str(), name.c_str(), city.c_str());
  server.send(200, "application/json", "{\"ok\":true,\"message\":\"mosque saved\"}");
}

// [MOSQUEE] POST /api/mawaqit/clear — ne plus suivre de mosquee : la box revient
// des maintenant aux horaires calcules (methode de /api/calculation/config).
// On efface la mosquee, donc plus de synchro automatique, ET ses horaires en
// memoire : sans ca, ils resteraient la reference jusqu'a 25 h. Les decalages
// mq_off_* restent : ils resserviront si on rechoisit une mosquee.
void handleMawaqitClear() {
  if (server.method() != HTTP_POST) {
    server.send(405, "application/json", "{\"error\":\"Method not allowed\"}");
    return;
  }
  if (!requireApiKey()) return;
  static const char *cles[] = { "mq_uuid", "mq_slug", "mq_name", "mq_city", "mq_ts",
                                "mq_fajr", "mq_sunrise", "mq_dhuhr", "mq_asr", "mq_maghrib", "mq_isha" };
  prefs.begin("adhancfg", false);
  for (const char *c : cles) prefs.remove(c);
  prefs.putULong("mq_sync_ts", 0);
  prefs.end();
  if (rtcPresent) scheduleNextPrayerAlarm(8);
  Serial.println("[MOSQUEE] Mosquee retiree : retour aux horaires calcules");
  server.send(200, "application/json", "{\"ok\":true,\"source\":\"calculated\"}");
}

// [3.0.61] Mawaqit n'est plus interroge (29/10/2026). Son API refuse tout le
// monde depuis le 06/10/2026, et les box rattachees a une mosquee retentaient
// quand meme toutes les 6 h une requete refusee. La box calcule seule, avec sa
// methode, son ecole et ses decalages. Garde pour /api/mawaqit/sync.
bool performMawaqitSync(String &errorMsg) {
  errorMsg = "Mawaqit n'est plus interroge : horaires calcules par la box";
  return false;
}

void handleMawaqitSync() {
  if (server.method() != HTTP_POST) {
    server.send(405, "application/json", "{\"error\":\"Method not allowed\"}");
    return;
  }
  if (!requireApiKey()) return;

  String err;
  if (performMawaqitSync(err)) {
    scheduleNextPrayerAlarm(8);
    server.send(200, "application/json", "{\"ok\":true,\"message\":\"times synced\"}");
  } else {
    server.send(500, "application/json", "{\"error\":\"" + err + "\"}");
  }
}

// Debug endpoint: dump stored Mawaqit times and freshness status
void handleMawaqitDebug() {
  prefs.begin("adhancfg", true);
  String mq_uuid = prefs.getString("mq_uuid", "");
  String mq_fajr = prefs.getString("mq_fajr", "");
  String mq_sunrise = prefs.getString("mq_sunrise", "");
  String mq_dhuhr = prefs.getString("mq_dhuhr", "");
  String mq_asr = prefs.getString("mq_asr", "");
  String mq_maghrib = prefs.getString("mq_maghrib", "");
  String mq_isha = prefs.getString("mq_isha", "");
  unsigned long mq_sync_ts = prefs.getULong("mq_sync_ts", 0);
  prefs.end();

  String json = "{";
  json += "\"uuid\":\"" + mq_uuid + "\",";
  json += "\"times\":{";
  json += "\"fajr\":\"" + mq_fajr + "\",";
  json += "\"sunrise\":\"" + mq_sunrise + "\",";
  json += "\"dhuhr\":\"" + mq_dhuhr + "\",";
  json += "\"asr\":\"" + mq_asr + "\",";
  json += "\"maghrib\":\"" + mq_maghrib + "\",";
  json += "\"isha\":\"" + mq_isha + "\"";
  json += "},";
  json += "\"sync_ts\":" + String(mq_sync_ts) + ",";

  if (rtcPresent) {
    unsigned long now_epoch = rtc.now().unixtime();
    unsigned long age_sec = (mq_sync_ts > 0 && now_epoch >= mq_sync_ts) ? (now_epoch - mq_sync_ts) : 999999UL;
    float age_hours = age_sec / 3600.0;
    bool fresh = (age_sec < 25UL * 3600UL);
    json += "\"now_epoch\":" + String(now_epoch) + ",";
    json += "\"age_seconds\":" + String(age_sec) + ",";
    json += "\"age_hours\":" + String(age_hours, 2) + ",";
    json += "\"fresh\":" + String(fresh ? "true" : "false");
  } else {
    json += "\"rtc_error\":true";
  }

  json += "}";
  server.send(200, "application/json", json);
}

void getCalculationAngles(double &fajrAngle, double &ishaAngle, String &methodName) {
  fajrAngle = 18.0;
  ishaAngle = 17.0;
  methodName = "mwl";

  prefs.begin("adhancfg", true);
  // [3.0.58] Une box rattachee a une mosquee et jamais reglee calcule en UOIF,
  // comme le faisait le repli Aladhan depuis la fermeture de Mawaqit : retirer
  // ce repli ne doit pas avancer son Fajr d'une demi-heure (MWL).
  const bool mosquee = prefs.getString("mq_uuid", "").length() > 0;
  String method = prefs.getString("calc_method", mosquee ? "uoif" : "mwl");
  double customFajr = prefs.getFloat("calc_fajr_angle", 18.0f);
  double customIsha = prefs.getFloat("calc_isha_angle", 17.0f);
  prefs.end();

  method.toLowerCase();
  methodName = method;

  if (method == "isna") {
    fajrAngle = 15.0;
    ishaAngle = 15.0;
  } else if (method == "uoif") {
    fajrAngle = 12.0;
    ishaAngle = 12.0;
  } else if (method == "egypt") {
    fajrAngle = 19.5;
    ishaAngle = 17.5;
  } else if (method == "karachi") {
    fajrAngle = 18.0;
    ishaAngle = 18.0;
  } else if (method == "custom") {
    fajrAngle = customFajr;
    ishaAngle = customIsha;
  } else {
    methodName = "mwl";
    fajrAngle = 18.0;
    ishaAngle = 17.0;
  }
}

// [ECOLE] Ecole juridique de l'Asr : 0 = standard (chafeite, malikite,
// hanbalite : l'ombre d'un objet egale sa hauteur, plus l'ombre de midi),
// 1 = hanafite (deux fois sa hauteur, Asr plus tardif). Avant le 19/10/2026
// l'app l'envoyait mais la box l'ignorait : un client hanafite lisait dans
// l'app un Asr plus tardif que celui que la box jouait (a Paris, 32 min en
// decembre, 75 min en juin).
int ecoleAsr() {
  prefs.begin("adhancfg", true);
  // [3.0.58] Hanafite par defaut pour une box rattachee a une mosquee et jamais
  // reglee : c'est l'Asr que lui donnait le repli Aladhan (school=1).
  const bool mosquee = prefs.getString("mq_uuid", "").length() > 0;
  int ecole = prefs.getInt("calc_school", mosquee ? 1 : 0);
  prefs.end();
  return ecole == 1 ? 1 : 0;
}

// Configure calculation method/angles for fallback prayer times
// GET -> current config, POST -> save config
void handleCalculationConfig() {
  if (server.method() == HTTP_GET) {
    double fajrAngle, ishaAngle;
    String methodName;
    getCalculationAngles(fajrAngle, ishaAngle, methodName);
    String out = "{\"method\":\"" + methodName + "\",\"school\":" + String(ecoleAsr()) + ",\"high_lat\":" + String(regleHauteLatitude()) + ",\"fajr_angle\":" + String(fajrAngle, 1) + ",\"isha_angle\":" + String(ishaAngle, 1) + "}";
    server.send(200, "application/json", out);
    return;
  }

  if (server.method() != HTTP_POST) {
    server.send(405, "application/json", "{\"error\":\"Method not allowed\"}");
    return;
  }

  String body = getRequestBody();
  Serial.print("/api/calculation/config body: ");
  Serial.println(body);

  auto extractJsonNumber = [&](const String &src, const char *key, double defVal) -> double {
    int k = src.indexOf(String("\"") + key + "\"");
    if (k < 0) return defVal;
    int colon = src.indexOf(':', k);
    if (colon < 0) return defVal;
    int endp = src.indexOf(',', colon);
    if (endp < 0) endp = src.indexOf('}', colon);
    if (endp < 0) return defVal;
    String v = src.substring(colon + 1, endp);
    v.trim();
    return v.toFloat();
  };

  String method = parseJsonString(body, "method");
  if (method.length() == 0) method = "mwl";
  method.toLowerCase();

  if (!(method == "mwl" || method == "isna" || method == "uoif" || method == "egypt" || method == "karachi" || method == "custom")) {
    server.send(400, "application/json", "{\"error\":\"Invalid method\"}");
    return;
  }

  double customFajr = extractJsonNumber(body, "fajr_angle", 18.0);
  double customIsha = extractJsonNumber(body, "isha_angle", 17.0);
  if (customFajr < 10.0 || customFajr > 25.0) customFajr = 18.0;
  if (customIsha < 10.0 || customIsha > 25.0) customIsha = 17.0;

  // [ECOLE] « school » est facultatif (0 standard, 1 hanafite) : l'ecran
  // Mosquee de l'app n'envoie que la methode, il ne doit pas remettre un
  // hanafite en standard.
  double ancienFajr, ancienIsha;
  String ancienneMethode;
  getCalculationAngles(ancienFajr, ancienIsha, ancienneMethode);
  const int ancienneEcole = ecoleAsr();
  int ecole = ancienneEcole;
  if (body.indexOf("\"school\"") >= 0) ecole = (extractJsonNumber(body, "school", 0) >= 0.5) ? 1 : 0;
  // [HAUTE LAT 3.0.61] « high_lat » facultatif lui aussi (0 aucune, 1 milieu,
  // 2 septieme, 3 angle) : l'app d'aujourd'hui ne l'envoie pas.
  const int ancienneRegle = regleHauteLatitude();
  int regle = ancienneRegle;
  if (body.indexOf("\"high_lat\"") >= 0) {
    const int r = (int)extractJsonNumber(body, "high_lat", 3);
    regle = (r >= 0 && r <= 3) ? r : 3;
  }

  prefs.begin("adhancfg", false);
  prefs.putString("calc_method", method);
  prefs.putFloat("calc_fajr_angle", (float)customFajr);
  prefs.putFloat("calc_isha_angle", (float)customIsha);
  if (body.indexOf("\"school\"") >= 0) prefs.putInt("calc_school", ecole);   // jamais d'office
  if (body.indexOf("\"high_lat\"") >= 0) prefs.putInt("calc_hlr", regle);
  prefs.end();

  // [ECOLE] Les horaires « mosquee » en memoire viennent en pratique du repli
  // Aladhan (Mawaqit refuse tout le monde depuis le 06/10/2026), donc de
  // l'ANCIENNE methode : gardes, ils resteraient la reference jusqu'a 25 h et
  // l'apercu de l'app ne bougerait pas. On les perime : la box repasse tout de
  // suite au calcul, et la synchro automatique repart dans la minute avec le
  // nouveau reglage (meme mecanisme que la bascule ete/hiver).
  double nouveauFajr, nouvelIsha;
  String nouvelleMethode;
  getCalculationAngles(nouveauFajr, nouvelIsha, nouvelleMethode);
  if (nouvelleMethode != ancienneMethode || ecole != ancienneEcole || regle != ancienneRegle
      || fabs(nouveauFajr - ancienFajr) > 0.01 || fabs(nouvelIsha - ancienIsha) > 0.01) {
    prefs.begin("adhancfg", false);
    prefs.putULong("mq_sync_ts", 0);
    prefs.end();
    Serial.printf("[ECOLE] Calcul change (%s/%d -> %s/%d) : horaires mosquee perimes\n",
                  ancienneMethode.c_str(), ancienneEcole, nouvelleMethode.c_str(), ecole);
  }

  if (rtcPresent) scheduleNextPrayerAlarm(7);

  String out = "{\"ok\":true,\"method\":\"" + method + "\",\"school\":" + String(ecole) + ",\"fajr_angle\":" + String(customFajr, 1) + ",\"isha_angle\":" + String(customIsha, 1) + "}";
  server.send(200, "application/json", out);
}

// GET/POST /api/adhan/config - Manage adhan track selection and duaa settings
void handleAdhanConfig() {
  if (server.method() == HTTP_GET) {
    // Return current adhan configuration
    prefs.begin("adhancfg", true);
    int fajr_track = prefs.getInt("ah_fajr_trk", 3);
    int dhuhr_track = prefs.getInt("ah_dhuhr_trk", 2);
    int asr_track = prefs.getInt("ah_asr_trk", 2);
    int maghrib_track = prefs.getInt("ah_magh_trk", 2);
    int isha_track = prefs.getInt("ah_isha_trk", 2);
    bool fajr_duaa = prefs.getBool("ah_fajr_duaa", true);
    bool dhuhr_duaa = prefs.getBool("ah_dhuhr_duaa", true);
    bool asr_duaa = prefs.getBool("ah_asr_duaa", true);
    bool maghrib_duaa = prefs.getBool("ah_magh_duaa", true);
    bool isha_duaa = prefs.getBool("ah_isha_duaa", true);

    bool fajr_enabled = prefs.getBool("ah_fajr_en", true);
    bool dhuhr_enabled = prefs.getBool("ah_dhuhr_en", true);
    bool asr_enabled = prefs.getBool("ah_asr_en", true);
    bool maghrib_enabled = prefs.getBool("ah_magh_en", true);
    bool isha_enabled = prefs.getBool("ah_isha_en", true);

    int globalVol = prefs.getInt("volume", 20);
    int fajr_volume = prefs.getInt("ah_fajr_vol", globalVol);
    int dhuhr_volume = prefs.getInt("ah_dhuhr_vol", globalVol);
    int asr_volume = prefs.getInt("ah_asr_vol", globalVol);
    int maghrib_volume = prefs.getInt("ah_magh_vol", globalVol);
    int isha_volume = prefs.getInt("ah_isha_vol", globalVol);
    prefs.end();

    String json = "{";
    json += "\"fajr_track\":" + String(fajr_track) + ",";
    json += "\"fajr_duaa\":" + String(fajr_duaa ? "true" : "false") + ",";
    json += "\"fajr_enabled\":" + String(fajr_enabled ? "true" : "false") + ",";
    json += "\"fajr_volume\":" + String(fajr_volume) + ",";
    json += "\"dhuhr_track\":" + String(dhuhr_track) + ",";
    json += "\"dhuhr_duaa\":" + String(dhuhr_duaa ? "true" : "false") + ",";
    json += "\"dhuhr_enabled\":" + String(dhuhr_enabled ? "true" : "false") + ",";
    json += "\"dhuhr_volume\":" + String(dhuhr_volume) + ",";
    json += "\"asr_track\":" + String(asr_track) + ",";
    json += "\"asr_duaa\":" + String(asr_duaa ? "true" : "false") + ",";
    json += "\"asr_enabled\":" + String(asr_enabled ? "true" : "false") + ",";
    json += "\"asr_volume\":" + String(asr_volume) + ",";
    json += "\"maghrib_track\":" + String(maghrib_track) + ",";
    json += "\"maghrib_duaa\":" + String(maghrib_duaa ? "true" : "false") + ",";
    json += "\"maghrib_enabled\":" + String(maghrib_enabled ? "true" : "false") + ",";
    json += "\"maghrib_volume\":" + String(maghrib_volume) + ",";
    json += "\"isha_track\":" + String(isha_track) + ",";
    json += "\"isha_duaa\":" + String(isha_duaa ? "true" : "false") + ",";
    json += "\"isha_enabled\":" + String(isha_enabled ? "true" : "false") + ",";
    json += "\"isha_volume\":" + String(isha_volume);
    json += "}";
    server.send(200, "application/json", json);
    return;
  }

  if (server.method() == HTTP_POST) {
    if (!requireApiKey()) return;
    // Parse and save adhan configuration
    String body = server.arg("plain");

    auto extractJsonBool = [&](const String &src, const char *key, bool defVal) -> bool {
      int idx = src.indexOf(String("\"") + key + "\":");
      if (idx < 0) return defVal;
      idx += strlen(key) + 3;
      while (idx < src.length() && (src[idx] == ' ' || src[idx] == '\t')) idx++;
      if (src.substring(idx, idx + 4) == "true") return true;
      if (src.substring(idx, idx + 5) == "false") return false;
      return defVal;
    };

    auto extractJsonNumber = [&](const String &src, const char *key, double defVal) -> double {
      int idx = src.indexOf(String("\"") + key + "\":");
      if (idx < 0) return defVal;
      idx += strlen(key) + 3;
      while (idx < src.length() && (src[idx] == ' ' || src[idx] == '\t')) idx++;
      int endIdx = idx;
      while (endIdx < src.length() && (isdigit(src[endIdx]) || src[endIdx] == '-' || src[endIdx] == '.')) endIdx++;
      if (endIdx > idx) return src.substring(idx, endIdx).toDouble();
      return defVal;
    };

    prefs.begin("adhancfg", true);
    int globalVol = prefs.getInt("volume", 20);
    prefs.end();

    int fajr_track = (int)extractJsonNumber(body, "fajr_track", 3);
    int dhuhr_track = (int)extractJsonNumber(body, "dhuhr_track", 2);
    int asr_track = (int)extractJsonNumber(body, "asr_track", 2);
    int maghrib_track = (int)extractJsonNumber(body, "maghrib_track", 2);
    int isha_track = (int)extractJsonNumber(body, "isha_track", 2);

    // Constrain to 1-21
    // [CATALOGUE] Jusqu'a 3.0.46 : 21 pistes, 99 depuis 3.0.47. Le catalogue donne a chaque voix
    // un numero neuf et ne le reutilise jamais (un fichier present n'est pas
    // retelecharge : reaffecter un numero ferait jouer la mauvaise voix).
    fajr_track = constrain(fajr_track, 1, PISTE_MAX);
    dhuhr_track = constrain(dhuhr_track, 1, PISTE_MAX);
    asr_track = constrain(asr_track, 1, PISTE_MAX);
    maghrib_track = constrain(maghrib_track, 1, PISTE_MAX);
    isha_track = constrain(isha_track, 1, PISTE_MAX);

    bool fajr_duaa = extractJsonBool(body, "fajr_duaa", true);
    bool dhuhr_duaa = extractJsonBool(body, "dhuhr_duaa", true);
    bool asr_duaa = extractJsonBool(body, "asr_duaa", true);
    bool maghrib_duaa = extractJsonBool(body, "maghrib_duaa", true);
    bool isha_duaa = extractJsonBool(body, "isha_duaa", true);

    bool fajr_enabled = extractJsonBool(body, "fajr_enabled", true);
    bool dhuhr_enabled = extractJsonBool(body, "dhuhr_enabled", true);
    bool asr_enabled = extractJsonBool(body, "asr_enabled", true);
    bool maghrib_enabled = extractJsonBool(body, "maghrib_enabled", true);
    bool isha_enabled = extractJsonBool(body, "isha_enabled", true);

    int fajr_volume = (int)extractJsonNumber(body, "fajr_volume", globalVol);
    int dhuhr_volume = (int)extractJsonNumber(body, "dhuhr_volume", globalVol);
    int asr_volume = (int)extractJsonNumber(body, "asr_volume", globalVol);
    int maghrib_volume = (int)extractJsonNumber(body, "maghrib_volume", globalVol);
    int isha_volume = (int)extractJsonNumber(body, "isha_volume", globalVol);

    fajr_volume = constrain(fajr_volume, 0, 30);
    dhuhr_volume = constrain(dhuhr_volume, 0, 30);
    asr_volume = constrain(asr_volume, 0, 30);
    maghrib_volume = constrain(maghrib_volume, 0, 30);
    isha_volume = constrain(isha_volume, 0, 30);

    prefs.begin("adhancfg", false);
    prefs.putInt("ah_fajr_trk", fajr_track);
    prefs.putInt("ah_dhuhr_trk", dhuhr_track);
    prefs.putInt("ah_asr_trk", asr_track);
    prefs.putInt("ah_magh_trk", maghrib_track);
    prefs.putInt("ah_isha_trk", isha_track);
    prefs.putBool("ah_fajr_duaa", fajr_duaa);
    prefs.putBool("ah_dhuhr_duaa", dhuhr_duaa);
    prefs.putBool("ah_asr_duaa", asr_duaa);
    prefs.putBool("ah_magh_duaa", maghrib_duaa);
    prefs.putBool("ah_isha_duaa", isha_duaa);

    prefs.putBool("ah_fajr_en", fajr_enabled);
    prefs.putBool("ah_dhuhr_en", dhuhr_enabled);
    prefs.putBool("ah_asr_en", asr_enabled);
    prefs.putBool("ah_magh_en", maghrib_enabled);
    prefs.putBool("ah_isha_en", isha_enabled);

    prefs.putInt("ah_fajr_vol", fajr_volume);
    prefs.putInt("ah_dhuhr_vol", dhuhr_volume);
    prefs.putInt("ah_asr_vol", asr_volume);
    prefs.putInt("ah_magh_vol", maghrib_volume);
    prefs.putInt("ah_isha_vol", isha_volume);
    prefs.end();

    Serial.printf("Adhan config saved: Fajr=%d (duaa:%d, en:%d, vol:%d), Dhuhr=%d (duaa:%d, en:%d, vol:%d), Asr=%d (duaa:%d, en:%d, vol:%d), Maghrib=%d (duaa:%d, en:%d, vol:%d), Isha=%d (duaa:%d, en:%d, vol:%d)\n",
                  fajr_track, fajr_duaa, fajr_enabled, fajr_volume,
                  dhuhr_track, dhuhr_duaa, dhuhr_enabled, dhuhr_volume,
                  asr_track, asr_duaa, asr_enabled, asr_volume,
                  maghrib_track, maghrib_duaa, maghrib_enabled, maghrib_volume,
                  isha_track, isha_duaa, isha_enabled, isha_volume);

    server.send(200, "application/json", "{\"ok\":true}");
    return;
  }

  server.send(405, "text/plain", "Method not allowed");
}



void handleDisconnectWifi() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP);
  server.send(200, "text/plain", "WiFi disconnected");
}

// Sync time from NTP server. Returns true on success.
// [HEURE] Prochaine tentative NTP automatique (millis). Sans elle, l'heure
// n'etait verifiee qu'au demarrage - et seulement si le Wi-Fi repondait en
// 15 s - ou quand l'app donnait le Wi-Fi. Apres une coupure de courant, la box
// Internet redemarre en meme temps que le boitier et met souvent plus longtemps :
// l'heure de secours n'etait alors plus jamais corrigee. Vu au banc le
// 26/09/2026 : RTC faussee de 2 h, redemarrage, heure toujours fausse.
static unsigned long _ntpProchain = 60000UL;

bool syncTimeFromNtp(unsigned long timeoutMs) {
  if (!WiFi.isConnected()) {
    Serial.println("Cannot sync NTP: no WiFi");
    return false;
  }
  // [HEURE] On attend une VRAIE reponse NTP. Jusqu'en 3.0.47, on attendait que
  // getLocalTime() rende une annee plausible ; mais depuis la 3.0.36 l'horloge
  // systeme est semee au demarrage depuis la RTC (pour le TLS) : getLocalTime()
  // reussissait donc tout de suite, SANS NTP, et on reecrivait dans la RTC sa
  // propre heure en la declarant « sure ». La derive n'etait jamais corrigee,
  // et apres une coupure pile a plat, l'heure de secours (last_epoch, parfois
  // vieille de plusieurs heures) devenait « sure » et les adhans sonnaient a
  // une heure fausse. Le statut SNTP, lui, ne passe a COMPLETED que sur une
  // reponse du serveur. Trouve en portant ce code vers le V2 (2.3.32).
  sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  bool repondu = false;
  unsigned long start = millis();
  while (millis() - start < timeoutMs) {
    if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) { repondu = true; break; }
    delay(200);
  }
  if (!repondu) {
    Serial.println("NTP : aucune reponse du serveur");
    _ntpProchain = millis() + 5UL * 60UL * 1000UL;     // on reessaiera dans 5 min
    return false;
  }
  _ntpProchain = millis() + 24UL * 3600UL * 1000UL;    // puis une fois par jour
  struct tm timeinfo;
  time_t maintenant = time(nullptr);
  gmtime_r(&maintenant, &timeinfo);   // configTime(0,0) : l'horloge systeme est en UTC
  int year = timeinfo.tm_year + 1900;
  int mon = timeinfo.tm_mon + 1;
  int day = timeinfo.tm_mday;
  int hour = timeinfo.tm_hour;
  int min = timeinfo.tm_min;
  int sec = timeinfo.tm_sec;
  Serial.printf("NTP UTC time: %04d-%02d-%02d %02d:%02d:%02d\n", year, mon, day, hour, min, sec);
  if (!rtcPresent) {
    Serial.println("RTC not present; cannot set time");
    return false;
  }
  // Le RTC recoit de l'UTC, sans aucun offset : c'est offsetLocalMin() qui
  // fabrique l'heure locale a la lecture, et lui seul connait l'heure d'ete.
  rtc.adjust(DateTime(year, mon, day, hour, min, sec));
  // La NVS peut porter un RTC encore en heure locale si le boitier n'avait
  // jamais demarre avec cette version : NTP vient de le remettre en UTC, donc
  // la migration n'a plus lieu d'etre.
  prefs.begin("adhancfg", false);
  prefs.putBool("rtc_en_utc", true);
  prefs.end();
  chargerFuseau();
  DateTime _loc = localNow();
  Serial.printf("RTC regle en UTC %04d-%02d-%02d %02d:%02d:%02d (local %02u:%02u, offset %+d min)\n",
                year, mon, day, hour, min, sec, _loc.hour(), _loc.minute(),
                offsetLocalMin(DateTime(year, mon, day, hour, min, sec)));
  // [COUPURES] heure sure -> adhans autorises + sauvegarde immediate
  _timeTrusted = true; _timeApprox = false;
  prefs.begin("adhancfg", false);
  prefs.putULong("last_epoch", rtc.now().unixtime());
  prefs.end();
  return true;
}

// [3.0.51] Serveur web, mDNS, OTA et MQTT demarrent une fois, au PREMIER reseau.
// Avant, seul un Wi-Fi present AU DEMARRAGE les lancait : une box allumee sans
// reseau (coupure de courant, partage de connexion eteint) retrouvait ensuite
// son Wi-Fi, mais plus rien ne repondait a l'application jusqu'au redemarrage
// suivant. loop() les lance desormais des que le Wi-Fi est la, quel que soit le
// chemin : reconnexion du pilote, nouvel essai des 60 s, appairage.
static bool g_servicesDemarres = false;
// Les routes ne se posent qu'une fois : startServices() et startConfigAP() les
// posaient chacun, et les deux chemins peuvent se suivre.
static bool g_routesPosees = false;

#if ENABLE_BLE
// ── BLE Provisioning functions ────────────────────────────────────────────────

void startBLEProvisioning(bool clignoter) {
  // remember previous LED scenario and enter BLINK mode for indication
  // [3.0.51] Sauf en arriere-plan (clignoter = false) : la box est configuree et
  // fonctionne, la lumiere reste celle que le client a choisie.
  if (clignoter) {
    if (prevLedScenario < 0) prevLedScenario = ledScenario;
    ledScenario = BLINK_INDEX;
  }

  // Initialize Wi-Fi STA mode so WiFi.macAddress() can read the actual hardware MAC
  WiFi.mode(WIFI_STA);

  // Build unique name from last 3 bytes of MAC.
  // [FIX] WiFi.macAddress() renvoie 00:00:00:00:00:00 tant que le pilote Wi-Fi
  // n'a pas fini de demarrer : toutes les box s'annoncaient alors sous le meme
  // nom 'AdhanBox-000000' et devenaient indiscernables en Bluetooth (deux
  // boitiers cote a cote, ou un client qui en possede deux). esp_read_mac() lit
  // la MAC directement dans l'eFuse, sans dependre du Wi-Fi — c'est deja la
  // source utilisee pour le SSID du point d'acces.
  uint8_t macBytes[6] = {0};
  esp_read_mac(macBytes, ESP_MAC_WIFI_STA);
  char sufBuf[7];
  snprintf(sufBuf, sizeof(sufBuf), "%02X%02X%02X",
           macBytes[3], macBytes[4], macBytes[5]);
  String suffix(sufBuf);
  String bleName = "AdhanBox-" + suffix;

  static bool bleInitialized = false;
  if (!bleInitialized) {
    BLEDevice::init(bleName.c_str());
    _bleServer = BLEDevice::createServer();
    _bleServer->setCallbacks(new _BLEServerCB());

    BLEService *svc = _bleServer->createService(BLE_SVC_UUID);

    BLECharacteristic *ssidChar = svc->createCharacteristic(BLE_SSID_UUID, BLECharacteristic::PROPERTY_WRITE);
    ssidChar->setCallbacks(new _BLESsidCB());

    BLECharacteristic *passChar = svc->createCharacteristic(BLE_PASS_UUID, BLECharacteristic::PROPERTY_WRITE);
    passChar->setCallbacks(new _BLEPassCB());

    _bleStatusChar = svc->createCharacteristic(
      BLE_STATUS_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
    _bleStatusChar->addDescriptor(new BLE2902());
    _bleStatusChar->setValue("waiting");

    // WiFi scan characteristic: app writes "scan" → ESP32 scans → notifies JSON results
    _bleWifiScanChar = svc->createCharacteristic(
      BLE_WIFI_SCAN_UUID,
      BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_NOTIFY);
    _bleWifiScanChar->addDescriptor(new BLE2902());
    _bleWifiScanChar->setCallbacks(new _BLEWifiScanCB());

    svc->start();

    BLEAdvertising *adv = BLEDevice::getAdvertising();
    adv->addServiceUUID(BLE_SVC_UUID);
    adv->setScanResponse(true);
    // Intervalle d'advertising court pour être détecté rapidement par iOS
    adv->setMinPreferred(0x06);  // ~3.75ms
    adv->setMaxPreferred(0x12);  // ~11.25ms
    bleInitialized = true;
  } else {
    // Reset status value when restarting provisioning
    if (_bleStatusChar) {
      _bleStatusChar->setValue("waiting");
    }
  }

  BLEDevice::startAdvertising();

  _bleActive = true;
  Serial.printf("[BLE] Advertising as '%s'\n", bleName.c_str());
}

void stopBLEProvisioning() {
  if (!_bleActive) return;
  _bleActive = false;

  // Déconnecter tout client connecté proprement avant d'arrêter l'advertising
  if (_bleServer && _bleClientConn) {
    Serial.println("[BLE] Deconnexion client avant arret...");
    _bleServer->disconnect(0);
    delay(300);  // laisser les callbacks onDisconnect se terminer
  }
  BLEDevice::stopAdvertising();
  BLEDevice::deinit(true);   // [V2] libere la RAM BLE
  _bleCredsReady = false;
  _bleClientConn = false;
  if (_bleFond) WiFi.setAutoReconnect(true);   // [3.0.51] coupee pendant le BLE d'arriere-plan
  _bleFond = false;
  Serial.println("[BLE] provisioning stopped");

  // restore previous LED scenario if present
  if (prevLedScenario >= 0) {
    ledScenario = prevLedScenario;
    prevLedScenario = -1;
  }
}

void startServices() {
  if (g_servicesDemarres) return;
  if (!g_routesPosees) { setupServerRoutes(); g_routesPosees = true; }
  server.begin();
  Serial.println("[WiFi] Web server started — http://" + WiFi.localIP().toString());

  if (MDNS.begin("adhanbox")) {
    MDNS.addService("http", "tcp", 80);
    Serial.println("[mDNS] adhanbox.local");
  }
  setupOTA();
  
  // Init MQTT if configured
  prefs.begin("adhancfg", true);
  String broker = prefs.getString("mqtt_broker", "");
  prefs.end();
  if (broker.length() > 0) {
    mqtt.setServer(broker.c_str(), MQTT_PORT);
    mqtt.setCallback(mqttCallback);
    Serial.printf("MQTT broker initialized: %s\n", broker.c_str());
  }
  g_servicesDemarres = true;
}

// Called from loop() — handles WiFi connection after credentials are received via BLE
void handleBLEProvisioning() {
  if (!_bleActive || !_bleCredsReady) return;
  _bleCredsReady = false;

  String ssid = _blePendingSSID;
  String pass = _blePendingPass;

  Serial.printf("[BLE] Connecting WiFi: %s\n", ssid.c_str());
  if (_bleStatusChar && _bleClientConn) {
    _bleStatusChar->setValue("connecting");
    _bleStatusChar->notify();
  }

  // Connect WiFi (BLE + WiFi coexist on ESP32)
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());

  unsigned long t0 = millis();
  while (millis() - t0 < 20000 && WiFi.status() != WL_CONNECTED) { if (_wdtArmed) esp_task_wdt_reset(); delay(300); }

  if (WiFi.status() == WL_CONNECTED) {
    String ip = WiFi.localIP().toString();
    Serial.printf("[BLE] WiFi OK — IP: %s\n", ip.c_str());

    // Save credentials
    prefs.begin("adhancfg", false);
    prefs.putString("wifi_ssid", ssid);
    prefs.putString("wifi_pass", pass);
    prefs.end();

    // Notify Flutter with IP
    String payload = "{\"ok\":true,\"ip\":\"" + ip + "\"}";
    if (_bleStatusChar) {
      _bleStatusChar->setValue(payload.c_str());
      if (_bleClientConn) {
        _bleStatusChar->notify();
        delay(400);
      }
    }

    // Stop BLE advertising and connections
    delay(100);
    stopBLEProvisioning();
    delay(100);

    // Start services
    startServices();
    wifiConnectState = WCS_CONNECTED;

    if (rtcPresent) {
      syncTimeFromNtp(10000);
      scheduleNextPrayerAlarm(15);
    }

  } else {
    Serial.println("[BLE] WiFi failed — wrong password?");
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    delay(300);

    if (_bleStatusChar) {
      _bleStatusChar->setValue("{\"ok\":false,\"error\":\"wifi_failed\"}");
      if (_bleClientConn) {
        _bleStatusChar->notify();
        delay(200);
      }
    }
    // Reset for retry
    _blePendingSSID = "";
    _blePendingPass = "";
    BLEDevice::startAdvertising();
    _bleActive = true;
    Serial.println("[BLE] Advertising restarted — waiting for new credentials");
  }
}
#endif
// ─────────────────────────────────────────────────────────────────────────────

// [3.0.51] L'adhan d'abord. Le BLE d'arriere-plan tient ~100 Ko de RAM interne,
// celle-la meme dont le canal audio a besoin (DMA) : demarrer le BLE a cote
// d'un son faisait deja planter la carte (voir /api/pair). Avant tout son, on
// le rend donc, client connecte ou pas ; l'appairage reprendra au prochain
// demarrage. Le BLE BLOQUANT (box neuve, appairage demande) n'est pas concerne :
// aucun son ne part pendant qu'il tourne.
void libererBlePourLeSon() {
#if ENABLE_BLE
  if (_bleActive && _bleFond) {
    Serial.println("[BLE] Un son va partir : arret du BLE d'arriere-plan, sa memoire revient a l'audio.");
    stopBLEProvisioning();
  }
#endif
}

// ── [DIRECT] Connexion directe : le Wi-Fi de la box ─────────────────────────
// Pour les foyers sans Wi-Fi. Une cliente passait par son partage de connexion
// et perdait l'application des qu'elle le coupait. La box ouvre ici son PROPRE
// reseau, protege par un mot de passe : le telephone s'y connecte et
// l'application parle a la box sur 192.168.4.1, sans Internet.
//   - tout seul : une box configuree SANS RESEAU depuis 5 min ouvre le sien, et
//     le referme des que le sien revient (si aucun telephone n'y est branche).
//     Une maison sans Wi-Fi l'a donc toujours, sans rien faire ;
//   - a la demande de l'application (POST /api/direct), box joignable : il se
//     referme apres 15 min sans aucun telephone ;
//   - en permanence (« maison sans Wi-Fi », reglage direct_perm) : ouvert des
//     le demarrage, jamais referme.
// PAS d'appui long sur le bouton tactile : essaye avant, et le TTP223 tient
// parfois des appuis tout seul (voir checkConfigButton), il ouvrirait le Wi-Fi
// sans que personne ne l'ait demande.
// Le mot de passe se deduit du jeton d'API, que seuls les telephones appaires
// connaissent : l'application le recalcule sans qu'il circule. Le nom du
// reseau reprend les 4 derniers caracteres de l'identifiant de la carte.
// Ce n'est PAS le point d'acces de configuration (startConfigAP : ouvert, sans
// mot de passe, reserve au cable) : aucune fenetre d'appairage ne s'y attache.
#define DIRECT_INACTIF_MS (15UL * 60UL * 1000UL)
#define DIRECT_AUTO_MS    (5UL * 60UL * 1000UL)    // sans reseau depuis 5 min : on ouvre
static bool g_directActif = false;
static bool g_directPermanent = false;
static bool g_directAuto = false;       // ouvert tout seul, faute de reseau
static unsigned long g_directDernierClient = 0;

String directSsid() {
  char ssid[32];
  snprintf(ssid, sizeof(ssid), "%s%04X", AP_SSID_PREFIX, (unsigned)(ESP.getEfuseMac() & 0xFFFF));
  return String(ssid);
}

// « adhanbox-direct: » + jeton -> SHA-256 -> 12 lettres faciles a taper (ni i,
// ni l, ni o), en trois groupes : « kmtr-bexa-pqzn ». 23^12 ~ 2^54. Le MEME
// calcul est dans l'application (lib/services/connexion_directe.dart) : les
// deux doivent bouger ensemble.
String directMotDePasse() {
  static const char ALPHA[] = "abcdefghjkmnpqrstuvwxyz";   // 23 lettres
  const String entree = "adhanbox-direct:" + _apiToken;
  unsigned char h[32];
  mbedtls_sha256((const unsigned char *)entree.c_str(), entree.length(), h, 0);
  char mdp[16];
  int k = 0;
  for (int i = 0; i < 12; i++) {
    if (i && i % 4 == 0) mdp[k++] = '-';
    mdp[k++] = ALPHA[h[i] % 23];
  }
  mdp[k] = 0;
  return String(mdp);
}

// Trois eclairs bleus : « le Wi-Fi de la box est ouvert ». Jamais pendant un son.
static void directSignal() {
  if (audio.isRunning() || !useAddressableLEDs) return;
  for (int i = 0; i < 3; i++) {
    stripSetAll(0, 70, 255); delay(160);
    stripSetAll(0, 0, 0);    delay(140);
  }
}

static void directEnregistrerPermanent(bool permanent) {
  if (permanent == g_directPermanent) return;
  g_directPermanent = permanent;
  prefs.begin("adhancfg", false);
  prefs.putBool("direct_perm", permanent);
  prefs.end();
}

// `automatique` : ouvert faute de reseau, referme quand il revient.
// `signal` : trois eclairs bleus, seulement quand quelqu'un vient de le
// demander (pas la nuit, pendant une coupure de la box internet).
void demarrerDirect(const char *cause, bool automatique = false, bool signal = true) {
  g_directDernierClient = millis();
  // Deja ouvert : une demande de l'application ne change pas son origine (ouvert
  // tout seul, il se refermera toujours au retour du reseau).
  if (g_directActif) { Serial.printf("[DIRECT] deja ouvert (%s)\n", cause); if (signal) directSignal(); return; }
  if (apRunning || _apiToken.length() == 0) return;
#if ENABLE_BLE
  // Point d'acces + serveur web + BLE : la memoire ne suit pas (voir /api/pair).
  if (_bleActive) stopBLEProvisioning();
#endif
  if (WiFi.status() != WL_CONNECTED) {
    // Personne a joindre : le pilote cesse de chercher, le point d'acces garde
    // son canal. Le nouvel essai des 60 s continue, mais seulement quand aucun
    // telephone n'est connecte a la box (voir loop()).
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false, false);
  }
  WiFi.mode(WIFI_AP_STA);            // garde la connexion a la maison si elle existe
  const String ssid = directSsid();
  if (!WiFi.softAP(ssid.c_str(), directMotDePasse().c_str())) {
    Serial.println("[DIRECT] le point d'acces refuse de s'ouvrir");
    return;
  }
  if (!g_routesPosees) { setupServerRoutes(); g_routesPosees = true; }
  server.begin();                    // sans effet s'il ecoute deja
  g_directActif = true;
  g_directAuto = automatique;        // seulement une fois ouvert pour de bon
  Serial.printf("[DIRECT] Wi-Fi de la box ouvert : %s, 192.168.4.1, %s (%s)\n", ssid.c_str(),
                g_directPermanent ? "permanent"
                : g_directAuto    ? "referme au retour du reseau"
                                  : "ferme apres 15 min sans telephone", cause);
  if (signal) directSignal();
}

void arreterDirect(const char *cause) {
  if (!g_directActif) return;
  WiFi.softAPdisconnect(true);       // coupe le point d'acces seul, garde le STA
  g_directActif = false;
  g_directAuto = false;
  if (WiFi.status() != WL_CONNECTED) WiFi.mode(WIFI_STA);   // le nouvel essai des 60 s reprend tel qu'avant
  WiFi.setAutoReconnect(true);       // coupee a l'ouverture si le reseau manquait
  Serial.printf("[DIRECT] Wi-Fi de la box ferme (%s)\n", cause);
}

// Une box qui a deja un Wi-Fi memorise (la NVS n'est relue qu'une fois par
// minute : ce test tourne chaque seconde pendant une coupure).
static bool directBoxConfiguree() {
  static unsigned long lu = 0;
  static bool dejaLu = false, oui = false;
  if (!dejaLu || millis() - lu > 60000UL) {
    dejaLu = true; lu = millis();
    prefs.begin("adhancfg", true);
    oui = prefs.getString("wifi_ssid", "").length() > 0;
    prefs.end();
  }
  return oui;
}

// Appele par loop(), une fois par seconde :
//  - ouvre le Wi-Fi de la box quand elle est sans reseau depuis 5 min (jamais
//    pendant le BLE : les deux ne tiennent pas en memoire ; celui du demarrage
//    dure 5 min, le Wi-Fi de la box suit donc de pres) ;
//  - le referme quand le reseau revient (ouvert tout seul), ou 15 min apres le
//    depart du dernier telephone (ouvert par l'application), jamais s'il est
//    permanent. Tant qu'un telephone y est branche, on n'y touche pas.
void directTick() {
  static unsigned long dernier = 0;
  static unsigned long horsReseauDepuis = 0;
  if (millis() - dernier < 1000) return;
  dernier = millis();
  const bool staOk = (WiFi.status() == WL_CONNECTED);
  if (staOk) horsReseauDepuis = 0;
  else if (!horsReseauDepuis) horsReseauDepuis = millis();

  if (!g_directActif) {
    // Ni pendant un son : ouvrir le point d'acces prend de la memoire et du
    // temps au pilote, le decodeur aurait faim. Ce sera juste apres.
    if (!staOk && millis() - horsReseauDepuis >= DIRECT_AUTO_MS && !_bleActive && !apRunning
        && !audio.isRunning() && directBoxConfiguree())
      demarrerDirect("pas de reseau depuis 5 min", true, false);
    return;
  }
  if (WiFi.softAPgetStationNum() > 0) { g_directDernierClient = millis(); return; }
  if (g_directPermanent) return;
  if (g_directAuto) {
    if (staOk) arreterDirect("reseau revenu");
    return;
  }
  if (millis() - g_directDernierClient > DIRECT_INACTIF_MS)
    arreterDirect("15 min sans telephone connecte");
}

// GET  /api/direct -> {"actif":..,"permanent":..,"auto":..,"ssid":"..","mdp":"..","clients":n,"ip":"192.168.4.1"}
// POST /api/direct {"actif":true|false, "permanent":true|false}
//   permanent:true ouvre aussi ; actif:false referme ET retire le permanent.
// Le mot de passe voyage ici en clair sur le reseau local, comme le jeton dans
// chaque requete : qui peut poser la question a deja le jeton, dont il se deduit.
void handleDirect() {
  if (!requireApiKey()) return;
  bool fermer = false;
  if (server.method() == HTTP_POST) {
    const String b = server.arg("plain");
    const bool aPerm = b.indexOf("\"permanent\"") >= 0;
    const bool perm = b.indexOf("\"permanent\":true") >= 0;
    const bool aActif = b.indexOf("\"actif\"") >= 0;
    const bool actif = b.indexOf("\"actif\":true") >= 0;
    if (aActif && !actif) {
      directEnregistrerPermanent(false);
      fermer = true;
    } else {
      if (aPerm) directEnregistrerPermanent(perm);
      if ((aActif && actif) || (aPerm && perm)) demarrerDirect("application");
    }
  }
  char buf[256];
  snprintf(buf, sizeof(buf),
           "{\"actif\":%s,\"permanent\":%s,\"auto\":%s,\"ssid\":\"%s\",\"mdp\":\"%s\",\"clients\":%d,\"ip\":\"192.168.4.1\"}",
           (g_directActif && !fermer) ? "true" : "false", g_directPermanent ? "true" : "false",
           (g_directAuto && !fermer) ? "true" : "false",
           directSsid().c_str(), directMotDePasse().c_str(),
           g_directActif ? (int)WiFi.softAPgetStationNum() : 0);
  server.send(200, "application/json", buf);
  // Fermer APRES avoir repondu : le telephone parle peut-etre par ce reseau-la.
  if (fermer) { delay(300); arreterDirect("application"); }
}

void startConfigAP() {
  if (apRunning) return;
  // remember previous LED scenario and enter BLINK mode for indication
  if (prevLedScenario < 0) prevLedScenario = ledScenario;
  ledScenario = BLINK_INDEX;
  // generate SSID with last 4 of MAC
  uint64_t mac = ESP.getEfuseMac();
  uint16_t suffix = (uint16_t)(mac & 0xFFFF);
  char ssid[32];
  snprintf(ssid, sizeof(ssid), "%s%04X", AP_SSID_PREFIX, suffix);
  WiFi.softAP(ssid);
  delay(100);
  // Start DNS server to capture all domain requests and point them to the AP IP
  IPAddress apIP = WiFi.softAPIP();
  dnsServer.start(DNS_PORT, "*", apIP);
  Serial.printf("DNS captive portal started on %s\n", apIP.toString().c_str());
  // Redirect any unknown HTTP requests to the root page (captive behaviour)
  server.onNotFound([&]() {
    String redirect = String("http://") + WiFi.softAPIP().toString();
    server.sendHeader("Location", redirect, true);
    server.send(302, "text/plain", "");
  });
  // Enregistrer toutes les routes et démarrer le serveur
  if (!g_routesPosees) { setupServerRoutes(); g_routesPosees = true; }
  server.begin();
  apRunning = true;
  apStartTime = millis();
  Serial.printf("Config AP started: %s\n", ssid);
}

#if MESURE_TACTILE
// ── [MESURE] Tactile integre de l'ESP32 : firmware de MESURE, jamais publie ──
// Le module TTP223 repond « appuye » ou non, et un parasite du son y passe
// pour un doigt : des adhans se coupent tout seuls chez des clients. Or GPIO6
// est aussi le canal tactile 6 de l'ESP32-S3 : avec une simple pastille de
// cuivre sur la broche du milieu de J4 (IO6 y arrive en direct, sans aucun
// composant), la puce mesure elle-meme un NOMBRE, qui monte quand un doigt
// approche. Avant d'ecrire le vrai detecteur, on mesure sur une box montee :
// repos, doigt pose, adhan fort sans toucher. Si le doigt ressort nettement
// au-dessus des parasites de l'adhan, la piste est bonne ; sinon, poussoir.
//   Page : http://<ip de la box>/mesure      Donnees : /api/mesure
// Dans ce firmware le bouton n'agit plus (checkConfigButton sort tout de
// suite) : la broche est en mesure. Les routes de mesure sont sans jeton :
// c'est un firmware d'atelier. Compiler avec -DMESURE_TACTILE=1.
#define MT_CANAL        6       // GPIO6 = canal tactile 6
#define MT_PERIODE_MS   5       // 200 mesures par seconde
#define MT_TAMPON       1024    // ~5 s de courbe pour la page
#define MT_MOY          20      // moyenne glissante de 100 ms : ce qu'un detecteur regarderait
#define MT_PHASE_MS     10000UL                    // repos et doigt : 10 s
#define MT_ADHAN_MAX_MS (10UL * 60UL * 1000UL)     // garde-fou de la phase adhan

struct MtStat {
  uint32_t n;
  uint64_t somme, somme2;
  uint32_t mini, maxi;          // mesures brutes
  uint32_t moyMin, moyMax;      // moyenne glissante de 100 ms
  uint32_t faux;                // phase adhan : passages au-dessus du seuil d'essai
};
static const MtStat MT_VIDE = {0, 0, 0, UINT32_MAX, 0, UINT32_MAX, 0, 0};
static MtStat mt_stat[4] = {MT_VIDE, MT_VIDE, MT_VIDE, MT_VIDE};   // [1] repos, [2] doigt, [3] adhan
static volatile uint8_t mt_phase = 0;                // phase en cours, 0 = aucune
static uint32_t mt_phaseDebut = 0, mt_phaseFin = 0;
static uint32_t *mt_tampon = nullptr;                // anneau des mesures brutes
static volatile uint32_t mt_seq = 0;                 // nombre total de mesures prises
static volatile uint32_t mt_brut = 0, mt_lisse = 0, mt_base = 0;
static volatile uint32_t mt_seuil = 0, mt_rearme = 0;   // detecteur d'essai de la phase adhan
static int mt_vol = 0, mt_piste = 0;
static bool mt_pret = false;
static touch_sensor_handle_t mt_capteur = nullptr;
static touch_channel_handle_t mt_canal = nullptr;
static portMUX_TYPE mt_verrou = portMUX_INITIALIZER_UNLOCKED;

// Tache de mesure, sur le coeur 0 et en priorite basse : la boucle (coeur 1)
// et le son ne la sentent pas. Lire la mesure ne coute rien, le materiel
// balaie la pastille en continu.
static void mtTache(void *) {
  uint32_t fen[MT_MOY] = {0};
  uint64_t fenSomme = 0;
  int fenN = 0, fenI = 0;
  bool auDessus = false;
  TickType_t reveil = xTaskGetTickCount();
  for (;;) {
    vTaskDelayUntil(&reveil, pdMS_TO_TICKS(MT_PERIODE_MS));
    uint32_t brut = 0, lisse = 0, base = 0;
    if (touch_channel_read_data(mt_canal, TOUCH_CHAN_DATA_TYPE_RAW, &brut) != ESP_OK) continue;
    touch_channel_read_data(mt_canal, TOUCH_CHAN_DATA_TYPE_SMOOTH, &lisse);
    touch_channel_read_data(mt_canal, TOUCH_CHAN_DATA_TYPE_BENCHMARK, &base);
    fenSomme += brut;
    fenSomme -= fen[fenI];
    fen[fenI] = brut;
    fenI = (fenI + 1) % MT_MOY;
    if (fenN < MT_MOY) fenN++;
    const uint32_t moy = (uint32_t)(fenSomme / fenN);
    portENTER_CRITICAL(&mt_verrou);
    mt_tampon[mt_seq % MT_TAMPON] = brut;
    mt_seq = mt_seq + 1;
    mt_brut = brut; mt_lisse = lisse; mt_base = base;
    const uint8_t ph = mt_phase;
    if (ph >= 1 && ph <= 3) {
      MtStat &s = mt_stat[ph];
      s.n++;
      s.somme += brut;
      s.somme2 += (uint64_t)brut * brut;
      if (brut < s.mini) s.mini = brut;
      if (brut > s.maxi) s.maxi = brut;
      // La moyenne glissante ne compte qu'une fois remplie de mesures de CETTE
      // phase : sinon son minimum garderait la trace de ce qui precedait.
      if (fenN == MT_MOY && s.n >= MT_MOY) {
        if (moy < s.moyMin) s.moyMin = moy;
        if (moy > s.moyMax) s.moyMax = moy;
      }
      // Detecteur d'essai : aurait-il vu un doigt pendant l'adhan ? Seuil a
      // mi-chemin entre le repos et le doigt, sur la moyenne de 100 ms.
      if (ph == 3 && mt_seuil) {
        if (!auDessus && moy > mt_seuil) { auDessus = true; s.faux++; }
        else if (auDessus && moy < mt_rearme) auDessus = false;
      }
    } else {
      auDessus = false;
    }
    portEXIT_CRITICAL(&mt_verrou);
  }
}

// Met la broche du bouton en mesure tactile et lance la tache. Appele a la fin
// de setup() : jusque-la la broche reste en entree tiree au 3V3, pour que la
// fenetre d'appairage du demarrage ne voie pas d'appui.
bool mtDemarrer() {
  mt_tampon = (uint32_t *)heap_caps_calloc(MT_TAMPON, sizeof(uint32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!mt_tampon) mt_tampon = (uint32_t *)calloc(MT_TAMPON, sizeof(uint32_t));
  if (!mt_tampon) { Serial.println("[MESURE] plus de memoire pour la courbe"); return false; }
  // Memes reglages que le coeur Arduino (touchRead) : 500 cycles, 0,5 a 2,2 V.
  touch_sensor_sample_config_t ech = {};
  ech.charge_times = 500;
  ech.charge_volt_lim_h = TOUCH_VOLT_LIM_H_2V2;
  ech.charge_volt_lim_l = TOUCH_VOLT_LIM_L_0V5;
  ech.idle_conn = TOUCH_IDLE_CONN_GND;
  ech.bias_type = TOUCH_BIAS_TYPE_SELF;
  touch_sensor_config_t cfg = {};
  cfg.power_on_wait_us = 256;
  cfg.meas_interval_us = 32.0f;
  cfg.max_meas_time_us = 0;
  cfg.sample_cfg_num = 1;
  cfg.sample_cfg = &ech;
  if (touch_sensor_new_controller(&cfg, &mt_capteur) != ESP_OK) { Serial.println("[MESURE] controleur tactile refuse"); return false; }
  touch_sensor_filter_config_t filtre = {};
  filtre.benchmark.filter_mode = TOUCH_BM_IIR_FILTER_4;
  filtre.benchmark.jitter_step = 4;
  filtre.benchmark.denoise_lvl = 1;
  filtre.data.smooth_filter = TOUCH_SMOOTH_IIR_FILTER_2;
  filtre.data.active_hysteresis = 2;
  filtre.data.debounce_cnt = 2;
  touch_sensor_config_filter(mt_capteur, &filtre);
  touch_channel_config_t canal = {};
  canal.active_thresh[0] = 2000;
  canal.charge_speed = TOUCH_CHARGE_SPEED_7;
  canal.init_charge_volt = TOUCH_INIT_CHARGE_VOLT_DEFAULT;
  if (touch_sensor_new_channel(mt_capteur, MT_CANAL, &canal, &mt_canal) != ESP_OK) { Serial.println("[MESURE] canal tactile refuse"); return false; }
  if (touch_sensor_enable(mt_capteur) != ESP_OK) { Serial.println("[MESURE] activation refusee"); return false; }
  if (touch_sensor_start_continuous_scanning(mt_capteur) != ESP_OK) { Serial.println("[MESURE] balayage refuse"); return false; }
  xTaskCreatePinnedToCore(mtTache, "mesure", 3072, nullptr, 1, nullptr, 0);
  mt_pret = true;
  Serial.println("[MESURE] tactile integre sur GPIO6 : page /mesure, le bouton n'agit plus dans ce firmware");
  return true;
}

static void mtDebut(uint8_t ph, uint32_t dureeMs) {
  // Phase adhan : seuil d'essai a mi-chemin entre le repos et le doigt, s'ils
  // ont ete mesures (rearmement au quart).
  uint32_t seuil = 0, rearme = 0;
  if (ph == 3 && mt_stat[1].n && mt_stat[2].n) {
    const double repos = (double)mt_stat[1].somme / mt_stat[1].n;
    const double doigt = (double)mt_stat[2].somme / mt_stat[2].n;
    if (doigt > repos + 2) {
      seuil = (uint32_t)(repos + (doigt - repos) * 0.5);
      rearme = (uint32_t)(repos + (doigt - repos) * 0.25);
    }
  }
  portENTER_CRITICAL(&mt_verrou);
  mt_stat[ph] = MT_VIDE;
  if (ph == 3) { mt_seuil = seuil; mt_rearme = rearme; }
  mt_phase = ph;
  portEXIT_CRITICAL(&mt_verrou);
  mt_phaseDebut = millis();
  mt_phaseFin = mt_phaseDebut + dureeMs;
}

// Appele par loop() : fin des phases (10 s pour le repos et le doigt ; fin de
// la piste, ou garde-fou de 10 min, pour l'adhan).
void mtTick() {
  if (!mt_pret || !mt_phase) return;
  const bool finTemps = (long)(millis() - mt_phaseFin) >= 0;
  const bool finAdhan = (mt_phase == 3) && !audio.isRunning() && (millis() - mt_phaseDebut > 2500);
  if (finTemps || finAdhan) {
    if (mt_phase == 3 && audio.isRunning()) stopPlay("mesure");
    mt_phase = 0;
  }
}

void handleMesureJson() {
  MtStat c[4];
  portENTER_CRITICAL(&mt_verrou);
  for (int i = 0; i < 4; i++) c[i] = mt_stat[i];
  const uint32_t seq = mt_seq, brut = mt_brut, lisse = mt_lisse, base = mt_base;
  const uint8_t ph = mt_phase;
  portEXIT_CRITICAL(&mt_verrou);
  uint32_t depuis = server.hasArg("depuis") ? (uint32_t)strtoul(server.arg("depuis").c_str(), nullptr, 10) : seq;
  if (depuis > seq) depuis = seq;              // la box a redemarre : la page repart de zero
  if (seq - depuis > 240) depuis = seq - 240;  // au plus 1,2 s de courbe par reponse
  long reste = ph ? (long)(mt_phaseFin - millis()) : 0;
  if (reste < 0) reste = 0;
  String s;
  s.reserve(3600);
  char b[260];
  snprintf(b, sizeof(b),
           "{\"pret\":%s,\"hz\":%d,\"seq\":%lu,\"brut\":%lu,\"lisse\":%lu,\"base\":%lu,\"phase\":%u,\"reste_ms\":%ld,"
           "\"joue\":%s,\"vol\":%d,\"piste\":%d,\"seuil\":%lu",
           mt_pret ? "true" : "false", 1000 / MT_PERIODE_MS, (unsigned long)seq, (unsigned long)brut,
           (unsigned long)lisse, (unsigned long)base, (unsigned)ph, reste,
           audio.isRunning() ? "true" : "false", mt_vol, mt_piste, (unsigned long)mt_seuil);
  s += b;
  auto stat = [&](const char *nom, const MtStat &t) {
    const double moy = t.n ? (double)t.somme / t.n : 0;
    double var = t.n ? (double)t.somme2 / t.n - moy * moy : 0;
    if (var < 0) var = 0;
    const bool fen = t.n && t.moyMin != UINT32_MAX;
    snprintf(b, sizeof(b),
             ",\"%s\":{\"n\":%lu,\"moy\":%.1f,\"ect\":%.1f,\"min\":%lu,\"max\":%lu,\"moy_min\":%lu,\"moy_max\":%lu,\"faux\":%lu}",
             nom, (unsigned long)t.n, moy, sqrt(var), (unsigned long)(t.n ? t.mini : 0), (unsigned long)t.maxi,
             (unsigned long)(fen ? t.moyMin : 0), (unsigned long)(fen ? t.moyMax : 0), (unsigned long)t.faux);
    s += b;
  };
  stat("repos", c[1]);
  stat("doigt", c[2]);
  stat("adhan", c[3]);
  s += ",\"pts\":[";
  char t[12];
  for (uint32_t i = depuis; i < seq; i++) {
    if (i > depuis) s += ',';
    ultoa(mt_tampon ? mt_tampon[i % MT_TAMPON] : 0, t, 10);
    s += t;
  }
  s += "]}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", s);
}

void handleMesurePhase() {
  if (!mt_pret) { server.send(503, "application/json", "{\"erreur\":\"capteur non demarre\"}"); return; }
  const int p = server.arg("p").toInt();
  if (p == 1 || p == 2) mtDebut((uint8_t)p, MT_PHASE_MS);
  else mt_phase = 0;
  handleMesureJson();
}

// La box joue la piste au volume demande et mesure jusqu'a la fin. La phase
// commence AVANT la lecture : le demarrage de l'ampli fait partie des parasites.
void handleMesureAdhan() {
  if (!mt_pret) { server.send(503, "application/json", "{\"erreur\":\"capteur non demarre\"}"); return; }
  if (!audio.sdOk()) { server.send(503, "application/json", "{\"erreur\":\"carte SD absente\"}"); return; }
  mt_piste = constrain(server.arg("piste").toInt(), 1, PISTE_MAX);
  mt_vol = constrain(server.arg("vol").toInt(), 0, 30);
  mtDebut(3, MT_ADHAN_MAX_MS);
  audio.volume(mt_vol);
  if (!playTrack(mt_piste)) {
    mt_phase = 0;
    server.send(404, "application/json", "{\"erreur\":\"piste introuvable sur la carte\"}");
    return;
  }
  handleMesureJson();
}

void handleMesureStop() {
  if (audio.isRunning()) stopPlay("mesure");
  mt_phase = 0;
  handleMesureJson();
}

// NB : comme pour index_html, que des fonctions ANONYMES dans le script (le
// generateur de prototypes d'Arduino ramasse « function nom(){ » en debut de
// ligne, meme dans une chaine).
const char mesure_html[] PROGMEM = R"MESURE(<!DOCTYPE html>
<html lang="fr"><head>
<meta charset="UTF-8"><meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>AdhanBox — Mesure du tactile</title>
<style>
  *{box-sizing:border-box;margin:0;padding:0}
  body{font-family:-apple-system,system-ui,sans-serif;background:#0f1512;color:#eaf2ed;padding:16px;max-width:560px;margin:0 auto;line-height:1.45}
  h1{font-size:19px;margin:6px 0 2px}
  .sous{font-size:13px;color:#9fb0a7;margin-bottom:14px}
  .card{background:#16201b;border:1px solid #26332c;border-radius:14px;padding:14px;margin-bottom:12px}
  .card h2{font-size:15px;margin-bottom:4px}
  .hint{font-size:13px;color:#9fb0a7;margin-bottom:6px}
  .gros{font-size:34px;font-weight:700;font-variant-numeric:tabular-nums}
  .petit{font-size:12.5px;color:#9fb0a7}
  canvas{width:100%;height:150px;display:block;margin-top:8px;background:#0f1512;border-radius:10px}
  button{display:block;width:100%;border:none;border-radius:11px;padding:13px;font-size:15px;font-weight:600;color:#fff;background:#12A67B;margin-top:8px}
  button:disabled{opacity:.45}
  button.rouge{background:#EF4444}
  .res{font-size:13.5px;margin-top:8px;font-variant-numeric:tabular-nums}
  .ligne{display:flex;gap:10px;align-items:center;margin-top:8px;font-size:14px}
  .ligne input[type=number]{width:70px;padding:9px;border-radius:9px;border:1px solid #26332c;background:#0f1512;color:#fff;font-size:15px}
  .ligne input[type=range]{flex:1}
  .verdict{font-size:15px;font-weight:600;margin-top:4px}
  .ok{color:#34d399}
  .moyen{color:#fbbf24}
  .mauvais{color:#f87171}
  table{width:100%;border-collapse:collapse;font-size:12.5px;margin-top:10px;font-variant-numeric:tabular-nums}
  td,th{padding:5px 3px;border-bottom:1px solid #26332c;text-align:right;font-weight:400}
  th{color:#9fb0a7}
  td:first-child,th:first-child{text-align:left}
</style></head><body>
<h1>Mesure du tactile intégré</h1>
<p class="sous">Pastille de cuivre sur la broche du milieu de J4, boîte fermée. Fais les trois mesures dans l'ordre.</p>

<div class="card">
  <div class="gros" id="brut">…</div>
  <div class="petit" id="etat">connexion…</div>
  <canvas id="courbe" width="1040" height="300"></canvas>
</div>

<div class="card">
  <h2>1. Repos</h2>
  <p class="hint">Ne touche à rien, aucun son. Dure 10 secondes.</p>
  <button id="b1">Mesurer le repos</button>
  <div class="res" id="r1">—</div>
</div>

<div class="card">
  <h2>2. Doigt posé</h2>
  <p class="hint">Pose le doigt sur le motif et garde-le posé, puis lance. Dure 10 secondes.</p>
  <button id="b2">Mesurer avec le doigt</button>
  <div class="res" id="r2">—</div>
</div>

<div class="card">
  <h2>3. Adhan fort, sans toucher</h2>
  <p class="hint">La box joue la piste au volume choisi. Ne la touche pas pendant la lecture.</p>
  <div class="ligne"><span>Piste</span><input type="number" id="piste" min="1" max="99" value="2">
    <span>Volume</span><input type="range" id="vol" min="1" max="30" value="20"><b id="volTxt">20</b></div>
  <button id="b3">Jouer l'adhan et mesurer</button>
  <button id="bStop" class="rouge">Arrêter</button>
  <div class="res" id="r3">—</div>
</div>

<div class="card">
  <h2>Résultat</h2>
  <div class="verdict" id="verdict">Fais les trois mesures.</div>
  <table id="tab"></table>
</div>

<script>
  var $ = function(id){ return document.getElementById(id); };
  var seq = 0, pts = [], dernier = null, MAXPTS = 1200;
  var fmt = function(v){ return Math.round(v).toLocaleString('fr-FR'); };
  var signe = function(v){ return (v >= 0 ? '+' : '−') + fmt(Math.abs(v)); };
  var pct = function(v, ref){ return ref ? (v / ref * 100).toFixed(2).replace('.', ',') + ' %' : ''; };

  var tracer = function(){
    var c = $('courbe'), g = c.getContext('2d'), W = c.width, H = c.height;
    g.clearRect(0, 0, W, H);
    if (pts.length < 2) return;
    var mn = Infinity, mx = -Infinity, i;
    for (i = 0; i < pts.length; i++) { if (pts[i] < mn) mn = pts[i]; if (pts[i] > mx) mx = pts[i]; }
    var repos = dernier && dernier.repos.n ? dernier.repos.moy : null;
    var seuil = dernier && dernier.seuil ? dernier.seuil : null;
    if (repos !== null) { mn = Math.min(mn, repos); mx = Math.max(mx, repos); }
    if (seuil !== null) { mn = Math.min(mn, seuil); mx = Math.max(mx, seuil); }
    var marge = Math.max((mx - mn) * 0.08, 4);
    mn -= marge; mx += marge;
    var y = function(v){ return H - (v - mn) / (mx - mn) * H; };
    var trait = function(v, couleur){
      g.strokeStyle = couleur; g.lineWidth = 2; g.setLineDash([10, 8]);
      g.beginPath(); g.moveTo(0, y(v)); g.lineTo(W, y(v)); g.stroke(); g.setLineDash([]);
    };
    if (repos !== null) trait(repos, '#5b6b63');
    if (seuil !== null) trait(seuil, '#EBD9A8');
    g.strokeStyle = '#34d399'; g.lineWidth = 2.5; g.beginPath();
    for (i = 0; i < pts.length; i++) {
      var x = i / (MAXPTS - 1) * W;
      if (i === 0) g.moveTo(x, y(pts[i])); else g.lineTo(x, y(pts[i]));
    }
    g.stroke();
  };

  var resultat = function(j){
    var R = j.repos, D = j.doigt, A = j.adhan;
    var ecart = function(t){ return Math.max(t.moy_max - t.moy, t.moy - t.moy_min, 0); };
    $('r1').textContent = R.n ? 'moyenne ' + fmt(R.moy) + ' · parasites ±' + fmt(ecart(R)) + ' (' + pct(ecart(R), R.moy) + ')' : '—';
    $('r2').textContent = !D.n ? '—' : !R.n ? 'moyenne ' + fmt(D.moy) + ' (mesure aussi le repos)'
      : 'moyenne ' + fmt(D.moy) + ' · signal du doigt ' + signe(D.moy - R.moy) + ' (' + pct(D.moy - R.moy, R.moy) + ')';
    var ref = R.n ? R.moy : A.moy;
    $('r3').textContent = !A.n ? '—'
      : 'pire écart vers le haut ' + signe(A.moy_max - ref) + ' · vers le bas ' + signe(A.moy_min - ref)
        + (j.seuil ? ' · faux appuis : ' + A.faux : '') + ' · ' + Math.round(A.n / j.hz) + ' s mesurées';
    var v = $('verdict'), txt = 'Fais les trois mesures.', cls = '';
    if (R.n && D.n) {
      var signal = D.moy - R.moy;
      if (signal <= 0) { txt = 'Le doigt ne fait pas monter la mesure : pastille ou fil mal branché ?'; cls = 'mauvais'; }
      else if (!A.n) { txt = 'Signal du doigt : ' + signe(signal) + '. Lance maintenant la mesure pendant l\'adhan.'; }
      else {
        var haut = Math.max(A.moy_max - R.moy, 1);
        var m = signal / haut;
        txt = 'Le doigt est ' + m.toFixed(1).replace('.', ',') + ' fois plus fort que le pire parasite de l\'adhan';
        if (m >= 3) { txt += ' : confortable.'; cls = 'ok'; }
        else if (m >= 1.5) { txt += ' : jouable, avec une protection quand le son parasite.'; cls = 'moyen'; }
        else { txt += ' : insuffisant.'; cls = 'mauvais'; }
        if (j.seuil) txt += ' Un détecteur simple aurait vu ' + A.faux + ' faux appui' + (A.faux > 1 ? 's' : '') + '.';
      }
    }
    v.textContent = txt; v.className = 'verdict ' + cls;
    var rang = function(nom, t){
      return '<tr><td>' + nom + '</td><td>' + (t.n ? fmt(t.moy) : '—') + '</td><td>' + (t.n ? fmt(t.min) + ' – ' + fmt(t.max) : '—')
        + '</td><td>' + (t.n ? fmt(t.moy_min) + ' – ' + fmt(t.moy_max) : '—') + '</td></tr>';
    };
    $('tab').innerHTML = '<tr><th></th><th>moyenne</th><th>brut, min – max</th><th>lissé 0,1 s, min – max</th></tr>'
      + rang('Repos', R) + rang('Doigt', D) + rang('Adhan', A);
  };

  var peindre = function(j){
    if (j.erreur) { $('etat').textContent = j.erreur; return; }
    dernier = j;
    if (j.seq < seq) pts = [];
    if (j.pts) { for (var i = 0; i < j.pts.length; i++) pts.push(j.pts[i]); }
    if (pts.length > MAXPTS) pts = pts.slice(pts.length - MAXPTS);
    seq = j.seq;
    $('brut').textContent = fmt(j.brut);
    var noms = ['', 'mesure du repos', 'mesure avec le doigt', 'mesure pendant l\'adhan'];
    $('etat').textContent = !j.pret ? 'capteur non démarré'
      : (j.phase ? noms[j.phase] + ' en cours' + (j.phase < 3 ? ' — encore ' + Math.ceil(j.reste_ms / 1000) + ' s' : '') : 'en attente')
        + (j.joue ? ' · son en cours' : '') + ' · lissé ' + fmt(j.lisse) + ' · base ' + fmt(j.base);
    $('b1').disabled = $('b2').disabled = $('b3').disabled = (j.phase !== 0);
    resultat(j);
    tracer();
  };

  var appel = function(url){
    return fetch(url).then(function(r){ return r.json(); }).then(peindre)
      .catch(function(){ $('etat').textContent = 'la box ne répond pas'; });
  };

  $('vol').oninput = function(){ $('volTxt').textContent = $('vol').value; };
  $('b1').onclick = function(){ appel('/api/mesure/phase?p=1'); };
  $('b2').onclick = function(){ appel('/api/mesure/phase?p=2'); };
  $('b3').onclick = function(){ appel('/api/mesure/adhan?piste=' + $('piste').value + '&vol=' + $('vol').value); };
  $('bStop').onclick = function(){ appel('/api/mesure/stop'); };
  setInterval(function(){ appel('/api/mesure?depuis=' + seq); }, 400);
  appel('/api/mesure');
</script>
</body></html>
)MESURE";

void handleMesurePage() {
  server.sendHeader("Cache-Control", "no-store");
  server.send_P(200, "text/html", mesure_html);
}
#endif   // MESURE_TACTILE

/// Enregistre toutes les routes du serveur HTTP
void setupServerRoutes() {
  // Déclarer les headers HTTP personnalisés à conserver (obligatoire pour server.header())
  static const char *kCollectedHeaders[] = { "X-API-Key" };
  server.collectHeaders(kCollectedHeaders, 1);

  server.on("/", HTTP_GET, handleRoot);
  server.on("/set_location", HTTP_POST, handleSetLocation);
  server.on("/set_tz", HTTP_POST, handleSetTZ);
  server.on("/rtc_time", HTTP_GET, handleGetRTC);
  server.on("/prayer_times", HTTP_GET, handlePrayerTimes);
  server.on("/dump_status", HTTP_GET, handleDumpStatus);
  server.on("/led_test", HTTP_GET, handleLedTest);
  server.on("/set_led", HTTP_GET, handleSetLed);
  server.on("/led_off", HTTP_GET, handleLedOff);
  server.on("/scan_wifi", HTTP_GET, handleScanWifi);
  server.on("/setrtc", HTTP_GET, handleSetRTC);
  server.on("/set_rtc_manual", HTTP_POST, handleSetRtcManual);
  server.on("/set_alarm_test", HTTP_GET, handleSetAlarmTest);
  server.on("/cancel_alarms", HTTP_GET, handleCancelAlarms);
  server.on("/show_next_alarm", HTTP_GET, handleShowNextAlarm);
  server.on("/show_loc", HTTP_GET, handleShowLoc);
  server.on("/show_time", HTTP_GET, handleShowTime);
  server.on("/play", HTTP_GET, handlePlayTrack);
  server.on("/stopplay", HTTP_GET, handleStopPlay);
  server.on("/playtest", HTTP_GET, handlePlayTest);
  server.on("/set_volume", HTTP_POST, handleSetVolume);
  server.on("/get_volume", HTTP_GET, handleGetVolume);
  server.on("/set_brightness", HTTP_POST, handleSetBrightness);
  server.on("/get_brightness", HTTP_GET, handleGetBrightness);
  server.on("/connect_wifi", HTTP_POST, handleConnectWifi);
  server.on("/disconnect_wifi", HTTP_GET, handleDisconnectWifi);
  server.on("/stop_ap", HTTP_GET, []() {
    server.send(200, "text/plain", "AP stopped");
    stopConfigAP();
  });
  server.on("/api/calculation/config", HTTP_GET, handleCalculationConfig);
  server.on("/api/calculation/config", HTTP_POST, handleCalculationConfig);
  server.on("/sync_time", HTTP_GET, []() {
    bool ok = syncTimeFromNtp(10000);
    if (ok) {
      if (rtcPresent) scheduleNextPrayerAlarm(14);
      server.send(200, "text/plain", "Time synced");
    } else server.send(500, "text/plain", "Time sync failed");
  });
  server.on("/api/mawaqit/config", HTTP_POST, handleMawaqitConfig);
  server.on("/api/mawaqit/clear", HTTP_POST, handleMawaqitClear);    // [MOSQUEE] 3.0.50
  server.on("/api/mawaqit/sync", HTTP_POST, handleMawaqitSync);
  server.on("/api/mawaqit/debug", HTTP_GET, handleMawaqitDebug);
  server.on("/api/mawaqit/offsets", HTTP_GET, handleMawaqitGetOffsets);
  server.on("/api/mawaqit/offsets", HTTP_POST, handleMawaqitSetOffsets);
  server.on("/api/adhan/config", HTTP_GET, handleAdhanConfig);
  server.on("/api/adhan/config", HTTP_POST, handleAdhanConfig);

  // ===== API Aliases for Flutter App =====
  server.on("/api/config/timezone", HTTP_POST, handleSetTZ);
  server.on("/api/audio/volume", HTTP_POST, handleSetVolume);
  server.on("/api/led/brightness", HTTP_POST, handleSetBrightness);
  server.on("/api/led/brightness", HTTP_GET, handleGetBrightness);
  server.on("/api/led/scenario", HTTP_POST, handleSetLedScenario);
  server.on("/api/led/rgb", HTTP_POST, handleSetLedRgb);
  server.on("/api/mqtt/config", HTTP_GET, handleMqttConfig);
  server.on("/api/mqtt/config", HTTP_POST, handleMqttConfig);
  server.on("/api/wifi/status", HTTP_GET, handleWifiStatus);
  server.on("/api/firmware/version", HTTP_GET, handleFirmwareVersion);
  server.on("/api/azkarcoran", HTTP_GET, handleGetAzkarCoran);    // anciennes applications
  server.on("/api/azkarcoran", HTTP_POST, handleSetAzkarCoran);
  server.on("/api/rituels", HTTP_GET, handleGetRituels);          // [RITUELS]
  server.on("/api/rituels", HTTP_POST, handleSetRituels);         // [RITUELS]
  server.on("/api/content/sync", HTTP_POST, handleContentSync);
  server.on("/api/content/status", HTTP_GET, handleContentStatus);
  server.on("/api/sd/test", HTTP_POST, handleSdTest);            // [SD TEST] lancer (cle API)
  server.on("/api/sd/test", HTTP_GET, handleSdTest);             // [SD TEST] resultat
  server.on("/api/audio/list", HTTP_GET, handleAudioList);
  server.on("/api/audio/status", HTTP_GET, handleAudioStatus);   // [PLAYER] etat de lecture
  server.on("/api/audio/pause", HTTP_GET, handleAudioPause);     // [PLAYER] pause
  server.on("/api/audio/resume", HTTP_GET, handleAudioResume);   // [PLAYER] reprise
  server.on("/api/diag", HTTP_GET, handleDiag);
  server.on("/api/journal", HTTP_GET, handleJournal);   // [JOURNAL 3.0.60] ne coupe PAS le son
  server.on("/api/bouton", HTTP_GET, handleBouton);          // [BOUTON] capteur tactile
  server.on("/api/bruit", HTTP_GET, handleBruit);            // [BRUIT BLANC]
  server.on("/api/mosquee", HTTP_GET, handleMosqueeGet);     // [MOSQUEE] etat + sujets MQTT
  server.on("/api/mosquee", HTTP_POST, handleMosqueeSet);    // [MOSQUEE] activer / regler
  server.on("/api/direct", HTTP_GET, handleDirect);          // [DIRECT] Wi-Fi de la box
  server.on("/api/direct", HTTP_POST, handleDirect);         // [DIRECT] ouvrir / fermer / permanent
#if MESURE_TACTILE
  server.on("/mesure", HTTP_GET, handleMesurePage);          // [MESURE] firmware d'atelier, sans jeton
  server.on("/api/mesure", HTTP_GET, handleMesureJson);
  server.on("/api/mesure/phase", HTTP_GET, handleMesurePhase);
  server.on("/api/mesure/adhan", HTTP_GET, handleMesureAdhan);
  server.on("/api/mesure/stop", HTTP_GET, handleMesureStop);
#endif
#if ENABLE_BLE
  // Depuis la page web de la box : demande l'appairage BLE. Demarrer le BLE A CHAUD
  // (WiFi+web+audio en RAM) manque de memoire -> crash. On memorise la demande et on
  // REBOOTE : au boot (RAM fraiche) la box entre en appairage BLE de facon fiable,
  // avec le WiFi qui se reconnecte en fond (creds jamais effacees).
  server.on("/api/pair", HTTP_GET, [](){
    g_pairBootMagic = PAIR_BOOT_MAGIC;   // survit au reboot (memoire RTC)
    server.send(200, "application/json", "{\"ok\":true,\"msg\":\"Redemarrage en mode appairage (LED clignote ~5 min)\"}");
    delay(400);
    ESP.restart();
  });
#endif
  server.on("/api/audio/delete", HTTP_GET, handleAudioDelete);
  server.on("/api/audio/play", HTTP_GET, handlePlayFile);
  server.on("/api/audio/stream", HTTP_GET, handleAudioStream);   // [FLUX]
  server.on("/api/led/status", HTTP_GET, handleLedStatus);       // [ETAT REEL] etat LED complet
  server.on("/api/device/info", HTTP_GET, handleDeviceInfo);
  server.on("/api/factory_status", HTTP_GET, handleFactoryStatus);   // [USINE]
  server.on("/api/factory_reset", HTTP_POST, handleFactoryReset);    // [USINE]
  server.on("/ota/upload", HTTP_POST, handleOtaUploadComplete, handleOtaUpload);
  server.on("/update", HTTP_GET, handleUpdatePage);
#if ENABLE_BLE
  server.on("/api/start_ble", HTTP_GET, []() {
    if (!_bleActive) {
      startBLEProvisioning();
      server.send(200, "application/json", "{\"ok\":true,\"message\":\"BLE provisioning started\"}");
    } else {
      server.send(200, "application/json", "{\"ok\":true,\"message\":\"BLE already active\"}");
    }
  });
  server.on("/api/stop_ble", HTTP_GET, []() {
    stopBLEProvisioning();
    server.send(200, "application/json", "{\"ok\":true,\"message\":\"BLE stopped\"}");
  });
#endif
}

void stopConfigAP() {
  if (!apRunning) return;
  // Stop DNS captive server
  dnsServer.stop();
  Serial.println("DNS captive portal stopped");
  server.stop();
  WiFi.softAPdisconnect(true);
  apRunning = false;
  Serial.println("Config AP stopped");
  // restore previous LED scenario if present
  if (prevLedScenario >= 0) {
    ledScenario = prevLedScenario;
    prevLedScenario = -1;
  }
}

// Gestion bouton : appui simple direct (pas de latence)
// → stop adhan si en lecture, sinon cycle LED
// [V2] Flush differe de la couleur libre (roue chromatique) : ecrit la NVS une
// seule fois ~600ms apres le dernier changement, pas a chaque POST.
void ledFlushSave(){
  if(_ledDirty && (millis() - _ledDirtyAt) > 600){
    _ledDirty = false;
    prefs.begin("adhancfg", false);
    prefs.putBool("led_custom", true);
    prefs.putInt("led_cr", ledCustomR);
    prefs.putInt("led_cg", ledCustomG);
    prefs.putInt("led_cb", ledCustomB);
    prefs.end();
    Serial.printf("LED RGB sauvegarde %d,%d,%d\n", ledCustomR, ledCustomG, ledCustomB);
  }
}

// ── [BOUTON] Compteurs de diagnostic du capteur tactile ────────────────────
// Un TTP223 marginal se voit a ses chiffres : des appuis retenus alors que
// personne n'a touche la boite, des maintiens de plusieurs secondes (le chip
// recalibre sa base et relache tout seul), des rejets en rafale. Le banc les
// affiche : laisser la boite seule dix minutes et regarder si ca bouge.
// [BOUTON] Interrupteur du capteur tactile, boitier par boitier. Sur certaines
// boites le TTP223 est declenche par le SON du haut-parleur (nappe qui passe
// trop pres du capteur, vu au montage) : l'adhan s'arrete tout seul en pleine
// lecture, sans que personne ne touche la boite. Tant que la cause materielle
// n'est pas reprise sur la carte, on coupe le capteur CHEZ CELLES-LA, sans rien
// changer pour les autres — d'ou un reglage en NVS, actif par defaut.
// Le client ne perd que l'arret manuel et le changement de scene lumineuse
// depuis la boite ; les deux restent dans l'application. Rien ne depend de ce
// bouton pour le Wi-Fi (les commentaires de l'en-tete qui l'affirment datent du
// croquis d'origine : startConfigAP() n'a qu'un appelant, la commande serie).
bool boutonActif = true;

uint32_t g_btnActions = 0;    // appuis retenus (une action a ete faite)
uint32_t g_btnIgnores = 0;    // appuis rejetes (trop courts, ou fenetre bruyante)
uint32_t g_btnMaxMs   = 0;    // plus long maintien observe, en ms

// ── [BRUIT BLANC] Simple et double clic ─────────────────────────────────────
// Le bouton est lu toutes les 5 ms par une minuterie, pas par loop() : une requete
// de l'application peut retenir loop() 100 ms et avaler un clic.
#define CLIC_MIN_MS      35    // un clic de double clic ; seul, il en faut 80 comme avant
#define CLIC_SIMPLE_MS   80
#define CLIC_ECART_MS   450    // attente du deuxieme clic
static int g_clicRepos = HIGH;
static volatile bool     g_clicTenu = false;
static volatile uint32_t g_clicT0 = 0, g_clicN = 0;
static volatile uint32_t g_clicDebut[4], g_clicDuree[4];
static bool g_razVert = false;      // [RAZ] clignotement affiche, en attente de la confirmation
static bool g_razOublier = false;   // [RAZ] le double clic doit ignorer ce qui vient de se passer

static void clicEchantillon(void *) {
  static uint8_t memes = 0;
  const bool brut = digitalRead(CONFIG_BUTTON_PIN) != g_clicRepos;
  if (brut == g_clicTenu) { memes = 0; return; }
  if (++memes < 3) return;             // anti-rebond : trois lectures de suite
  memes = 0;
  const uint32_t m = millis();
  if (brut) g_clicT0 = m;
  else {
    g_clicDebut[g_clicN & 3] = g_clicT0;
    g_clicDuree[g_clicN & 3] = m - g_clicT0;
    g_clicN = g_clicN + 1;
  }
  g_clicTenu = brut;
}

// Lance la lecture par minuterie. Une seule fois, pour le double clic comme pour
// l'appui long. Faux la premiere fois : l'appelant laisse passer ce tour.
static bool clicPret(int repos) {
  static bool arme = false;
  if (arme) return true;
  g_clicRepos = repos;
  esp_timer_handle_t t = nullptr;
  esp_timer_create_args_t a = {};
  a.callback = clicEchantillon;
  a.name = "bouton";
  if (esp_timer_create(&a, &t) == ESP_OK) esp_timer_start_periodic(t, 5000);
  arme = true;
  return false;
}

// Ce que fait un appui seul quand rien ne joue : la lumiere suivante.
static void sceneSuivante() {
  ledCustomActive = false;   // le bouton reprend la main sur la couleur libre
  do {
    ledScenario = (ledScenario + 1) % TOTAL_SCENES;
  } while(ledScenario == BLINK_INDEX || ledScenario == SCENE_PRAYER);  // sauter clignotant AP + scene priere
  if(ledScenario == 0){ setLedDuty(0); if(useAddressableLEDs) stripSetAll(0,0,0); }
  prefs.begin("adhancfg", false);
  prefs.putInt("led_scenario", ledScenario);
  prefs.putBool("led_custom", false);
  prefs.end();
}

// Un son joue   : l'appui l'arrete tout de suite, et un deuxieme clic dans la
//                 foulee ne fait rien (un double clic arrete donc l'ocean).
// Rien ne joue  : un clic = lumiere suivante (apres l'attente du deuxieme),
//                 deux clics = bruit d'ocean.
static void boutonDoubleClic() {
  static uint32_t vus = 0, t0Traite = 0, fin1 = 0, duree1 = 0;
  static uint32_t muetDe = 0, muetDuree = 0;   // clics nes dans cette fenetre : ignores
  static bool attente = false;
  if (!clicPret(digitalRead(CONFIG_BUTTON_PIN))) return;
  if (g_razOublier) {                  // [RAZ] le maintien de 10 s n'est pas un clic
    g_razOublier = false;
    vus = g_clicN; t0Traite = g_clicT0; attente = false;
    return;
  }
  // Memes fenetres aveugles qu'avant : demarrage et association Wi-Fi.
  if (!boutonActif || wifiConnectState == WCS_CONNECTING || millis() < 5000) {
    if (vus != g_clicN) { g_btnIgnores += g_clicN - vus; vus = g_clicN; }
    t0Traite = g_clicT0; attente = false;
    return;
  }
  auto arreter = [&](uint32_t t0) {
    t0Traite = t0; attente = false; g_btnActions++;
    stopPlay("bouton tactile");
    g_coupure.boutonMs = 1;
    muetDe = t0; muetDuree = millis() - t0 + 450;   // stopPlay() a laisse descendre l'ocean
  };
  if (isPlaying && g_clicTenu && g_clicT0 != t0Traite && g_clicT0 - muetDe >= muetDuree
      && millis() - g_clicT0 >= CLIC_SIMPLE_MS) {
    arreter(g_clicT0);
    return;
  }
  while (vus != g_clicN) {
    const uint32_t debut = g_clicDebut[vus & 3], duree = g_clicDuree[vus & 3];
    vus++;
    if (duree > g_btnMaxMs) g_btnMaxMs = duree;
    if (debut == t0Traite) { if (g_coupure.boutonMs == 1) g_coupure.boutonMs = duree; continue; }
    if (debut - muetDe < muetDuree) continue;
    if (duree < CLIC_MIN_MS) { g_btnIgnores++; continue; }
    if (isPlaying) {
      // Deux tapes tres breves arretent aussi l'ocean, comme elles l'ont lance.
      const bool deux = audio.estBruit() && attente && debut - fin1 <= CLIC_ECART_MS;
      if (deux || duree >= CLIC_SIMPLE_MS) { arreter(debut); return; }
      g_btnIgnores++;
      attente = true; fin1 = debut + duree; duree1 = duree;
      continue;
    }
    if (attente && debut - fin1 <= CLIC_ECART_MS) {
      attente = false; g_btnActions += 2;
      Serial.println("[BRUIT] double clic");
      bruitLancer("le double clic");
      muetDe = debut; muetDuree = millis() - debut + 450;
      continue;
    }
    attente = true; fin1 = debut + duree; duree1 = duree;
  }
  if (attente && !g_clicTenu && millis() - fin1 > CLIC_ECART_MS) {
    attente = false;
    if (isPlaying) return;             // un son est parti entre-temps
    if (duree1 >= CLIC_SIMPLE_MS) { g_btnActions++; sceneSuivante(); }
    else g_btnIgnores++;
  }
}

// ── [RAZ] Remise a zero au bouton ───────────────────────────────────────────
// 10 s d'appui -> clignotement rouge/vert 5 s -> un nouvel appui pendant ce temps
// efface tout, comme « Tout effacer » dans la page de la box, mais sans reseau.
static void usineEffacer(char *buf, size_t n);

// Poussoir ou capteur tactile ? Un poussoir relache laisse la ligne en l'air :
// elle suit les tirages internes de la puce. Le TTP223 impose son niveau, quel
// que soit le tirage. Poussoir tenu au demarrage : la ligne est a la masse, on
// ne sait pas encore ; la question est reposee quand elle remonte.
static bool boutonEstPoussoir() {
  static bool poussoir = false;
  static uint32_t prochain = 0;
  if (poussoir || (int32_t)(millis() - prochain) < 0) return poussoir;
  prochain = millis() + 1000;
  if (digitalRead(CONFIG_BUTTON_PIN) != HIGH) return false;
  pinMode(CONFIG_BUTTON_PIN, INPUT_PULLDOWN);
  delayMicroseconds(200);
  const bool suitEnBas = digitalRead(CONFIG_BUTTON_PIN) == LOW;
  pinMode(CONFIG_BUTTON_PIN, INPUT_PULLUP);
  delayMicroseconds(200);
  poussoir = suitEnBas && digitalRead(CONFIG_BUTTON_PIN) == HIGH;
  if (poussoir) Serial.println("[RAZ] bouton poussoir reconnu : remise a zero au bouton possible");
  return poussoir;
}

// Vrai : le bouton est occupe par la remise a zero, rien d'autre ne doit le lire.
static bool razBouton() {
  static AppuiLong appui;
  static bool sceneNotee = false, customAvant = false;
  static uint32_t sceneT0 = 0;
  static int sceneAvant = 0;
  if (!boutonActif || !boutonEstPoussoir()) return false;
  if (!clicPret(HIGH)) return false;
  // L'appui change de lumiere des son debut : on note celle d'avant pour la
  // rendre si l'appui devient un maintien.
  if (g_clicTenu && (!sceneNotee || sceneT0 != g_clicT0)) {
    sceneNotee = true; sceneT0 = g_clicT0;
    sceneAvant = ledScenario; customAvant = ledCustomActive;
  }
  switch (appui.tick(millis(), isPlaying, g_clicTenu, g_clicT0, g_clicN, g_clicDebut, g_clicDuree)) {
    case AppuiLong::ALLUMER:
      Serial.println("[RAZ] 10 s d'appui : rouge/vert 5 s, un nouvel appui efface tout");
      if (ledScenario != sceneAvant || ledCustomActive != customAvant) {
        ledScenario = sceneAvant; ledCustomActive = customAvant;
        prefs.begin("adhancfg", false);
        prefs.putInt("led_scenario", ledScenario);
        prefs.putBool("led_custom", ledCustomActive);
        prefs.end();
      }
      g_razOublier = true;
      break;
    case AppuiLong::ETEINDRE:
      Serial.println("[RAZ] pas de confirmation : rien n'est efface");
      g_razOublier = true;
      break;
    case AppuiLong::EFFACER: {
      char buf[160];
      usineEffacer(buf, sizeof(buf));
      Serial.printf("[RAZ] remise a zero au bouton -> %s\n", buf);
      delay(400);
      ESP.restart();
      break;
    }
    default: break;
  }
  g_razVert = appui.vert();
  return g_razVert;
}

void checkConfigButton(){
#if !MESURE_TACTILE
  if (razBouton()) return;          // [RAZ]
  if (g_bruitPermis) { boutonDoubleClic(); return; }
#endif
  static bool inited = false;
  static int idleLevel = HIGH;      // niveau de repos capture au 1er passage
  static int lastState = HIGH;
  static unsigned long debounceTime = 0;
  const unsigned long DEBOUNCE_MS = 150;  // anti-rebond
  // Capture le niveau de repos au demarrage -> marche pour un TTP223 actif-haut
  // (repos bas) comme pour un bouton actif-bas (repos haut), sans se soucier de
  // la polarite. Un "appui" = niveau oppose au repos.
  if(!inited){ idleLevel = digitalRead(CONFIG_BUTTON_PIN); lastState = idleLevel; inited = true; return; }
  if(!boutonActif) return;          // [BOUTON] capteur coupe pour ce boitier
#if MESURE_TACTILE
  return;                           // [MESURE] la broche est en mesure tactile, plus de lecture numerique
#endif

  // [COUPURE] Avant : la PREMIERE lecture d'un niveau « appuye » declenchait,
  // une impulsion de quelques ms suffisait. Une nappe de haut-parleur qui passe
  // pres du capteur en produit au son. Desormais l'appui doit etre TENU
  // APPUI_MIN_MS d'affilee (un doigt tient bien plus ; le TTP223 lui-meme ne
  // sort jamais moins de ~60 ms), et on mesure sa duree totale : un faux appui
  // induit par le son dure tant que le son dure, un doigt lache.
  const unsigned long APPUI_MIN_MS = 80;
  static unsigned long appuiDepuis = 0;   // debut de l'appui en cours, 0 = relache
  static bool appuiTraite = false;        // deja agi pour cet appui
  int val = digitalRead(CONFIG_BUTTON_PIN);
  bool pressedNow = (val != idleLevel);
  if (!pressedNow) {
    if (appuiDepuis) {
      const uint32_t tenu = millis() - appuiDepuis;
      if (tenu > g_btnMaxMs) g_btnMaxMs = tenu;
      if (appuiTraite && g_coupure.boutonMs == 1) g_coupure.boutonMs = tenu;
      else if (!appuiTraite) g_btnIgnores++;
    }
    appuiDepuis = 0; appuiTraite = false; lastState = val;
    return;
  }
  if (!appuiDepuis) appuiDepuis = millis();
  // [BOUTON] Fenetres ou le capteur ment. La connexion Wi-Fi fait des salves
  // d'emission de plusieurs centaines de mA : le 3V3 plonge, la base du TTP223
  // se decale, et sa sortie part toute seule — Adel l'a vu s'allumer pile au
  // moment de l'association, sans que personne ne touche la boite. Idem les
  // premieres secondes apres le demarrage, pendant que le chip se calibre.
  // Personne n'appuie a ces instants-la : on ignore, et on compte.
  if (wifiConnectState == WCS_CONNECTING || millis() < 5000) {
    if (!appuiTraite) { appuiTraite = true; g_btnIgnores++; }
    return;
  }
  if (appuiTraite || millis() - appuiDepuis < APPUI_MIN_MS) return;
  if (millis() - debounceTime <= DEBOUNCE_MS) return;
  debounceTime = millis(); appuiTraite = true; lastState = val; g_btnActions++;
  {
    bool pressed = true;
    if(pressed){
      if(isPlaying){
        stopPlay("bouton tactile");               // remet lui-meme le scenario d'avant l'adhan
        g_coupure.boutonMs = 1;                      // sera remplace par la duree a la relache
        // [LED] On ne coupe PLUS la lumiere ici. stopPlay() vient de restaurer le
        // scenario qu'il y avait avant la scene de priere, et la couleur libre
        // (ledCustomActive) n'est jamais touchee pendant l'adhan : elle revient
        // d'elle-meme. Eteindre effacait le choix de l'utilisateur, et rendait un
        // appui volontaire indiscernable d'un redemarrage (demande d'Adel, 09/09).
      } else {
        sceneSuivante();
      }
    }
  }
}

// Load stored location (returns true if exists)
bool loadStoredLocation(double &outLat, double &outLon, double &outAcc) {
  prefs.begin("adhancfg", true);
  String latS = prefs.getString("lat", "");
  String lonS = prefs.getString("lon", "");
  String accS = prefs.getString("acc", "");
  prefs.end();
  if (latS.length() == 0 || lonS.length() == 0) return false;
  outLat = latS.toFloat();
  outLon = lonS.toFloat();
  outAcc = accS.length() ? accS.toFloat() : 9999.0;
  return true;
}

// --- Prayer times calculation (simplified, NOAA-based + twilight angles) ---
static double deg2rad(double d) {
  return d * M_PI / 180.0;
}
static double rad2deg(double r) {
  return r * 180.0 / M_PI;
}

// day of year from RTClib DateTime
static int dayOfYear(const DateTime &dt) {
  int mdays[] = { 0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
  int y = dt.year();
  bool leap = ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0));
  if (leap) mdays[2] = 29;
  else mdays[2] = 28;
  int month = dt.month();
  if (month < 1 || month > 12) return 1;  // invalid RTC data guard
  int doy = 0;
  for (int m = 1; m < month; m++) doy += mdays[m];
  doy += constrain((int)dt.day(), 1, mdays[month]);
  return doy;
}

// Calculate equation of time (minutes) and solar declination (radians) for given day
static void solarDeclinationAndEqtime(int doy, double &declRad, double &eqTimeMin) {
  double gamma = 2.0 * M_PI / 365.0 * (doy - 1 + 0.5);  // approximate at midday
  eqTimeMin = 229.18 * (0.000075 + 0.001868 * cos(gamma) - 0.032077 * sin(gamma) - 0.014615 * cos(2 * gamma) - 0.040849 * sin(2 * gamma));
  declRad = 0.006918 - 0.399912 * cos(gamma) + 0.070257 * sin(gamma) - 0.006758 * cos(2 * gamma) + 0.000907 * sin(2 * gamma) - 0.002697 * cos(3 * gamma) + 0.00148 * sin(3 * gamma);
}

// compute hour angle degrees for given zenith (degrees), latitude (rad) and decl (rad)
static bool hourAngleForZenith(double zenithDeg, double latRad, double declRad, double &Hdeg) {
  double zenRad = deg2rad(zenithDeg);
  double cosH = (cos(zenRad) - sin(latRad) * sin(declRad)) / (cos(latRad) * cos(declRad));
  if (cosH > 1.0 || cosH < -1.0) return false;  // sun never reaches this zenith
  double H = acos(cosH);
  Hdeg = rad2deg(H);
  return true;
}

// [HAUTE LAT 3.0.61] Regle pour les nuits courtes de l'ete (calc_hlr) :
// 0 aucune, 1 milieu de la nuit, 2 septieme de la nuit, 3 selon l'angle (la
// regle par defaut d'Aladhan, donc celle de nos box a mosquee du temps du
// repli Aladhan). Sans regle, des Bordeaux et Lyon en MWL le soleil ne descend
// plus a 18 degres en juin : pas de Fajr (Paris : 20 jours), et l'Isha tombe
// apres minuit (68 nuits), ou il n'etait jamais joue (voir computeNextPrayer).
int regleHauteLatitude() {
  prefs.begin("adhancfg", true);
  int r = prefs.getInt("calc_hlr", 3);
  prefs.end();
  return (r >= 0 && r <= 3) ? r : 3;
}

// Fajr jamais avant le lever moins une part de la nuit, Isha jamais apres le
// coucher plus la meme part ; la part depend de la regle (1/2, 1/7, angle/60).
// Appliquee quand l'horaire manque ou depasse la borne, comme PrayTimes et
// Aladhan (adjustHighLats). t[] en minutes depuis minuit : un Isha borne peut
// depasser 1440 (apres minuit), c'est voulu, computeNextPrayer le place demain.
static void appliquerRegleHauteLatitude(double t[6], double angleFajr, double angleIsha, int regle) {
  if (regle == 0 || isnan(t[1]) || isnan(t[4])) return;
  const double nuit = 1440.0 - (t[4] - t[1]);           // du coucher au lever
  double partFajr = nuit / 2.0, partIsha = nuit / 2.0;   // 1 : milieu de la nuit
  if (regle == 2) { partFajr = nuit / 7.0; partIsha = nuit / 7.0; }
  else if (regle == 3) { partFajr = nuit * angleFajr / 60.0; partIsha = nuit * angleIsha / 60.0; }
  if (isnan(t[0]) || t[1] - t[0] > partFajr) t[0] = t[1] - partFajr;
  if (isnan(t[5]) || t[5] - t[4] > partIsha) t[5] = t[4] + partIsha;
}

// format minutes (local) into hh:mm string
static String formatTimeFromMinutes(double minutes) {
  if (isnan(minutes)) return String("--:--");
  int mins = (int)round(minutes);
  mins = (mins + 24 * 60) % (24 * 60);
  int h = mins / 60;
  int m = mins % 60;
  char buf[8];
  snprintf(buf, sizeof(buf), "%02d:%02d", h, m);
  return String(buf);
}

// Compute and print prayer times for a given date using stored location
void computeAndPrintPrayerTimes(const DateTime &date) {
  double lat, lon, acc;
  if (!loadStoredLocation(lat, lon, acc)) {
    Serial.println("No stored location - cannot compute prayer times.");
    return;
  }
  int doy = dayOfYear(date);
  double decl, eqt;
  solarDeclinationAndEqtime(doy, decl, eqt);
  // timezone offset: prefer stored tz_offset_min, otherwise estimate from longitude
  prefs.begin("adhancfg", true);
  bool fuseauRegle = (prefs.getInt("tz_offset_min", 0x7fffffff) != 0x7fffffff);
  prefs.end();
  int tzMin;
  int tz;
  if (fuseauRegle) {
    DateTime midi(date.year(), date.month(), date.day(), 12, 0, 0);
    tzMin = offsetLocalMin(heureUtc(midi));   // offset en vigueur ce jour-la, cf. computePrayerTimesForDate
    tz = tzMin / 60;
  } else {
    tz = (int)round(lon / 15.0);
    tzMin = tz * 60;
  }
  // solar noon in minutes (local time)
  double solarNoon = 720.0 - 4.0 * lon - eqt + tzMin;
  // sunrise/sunset (zenith 90.833)
  double Hsun_deg;
  bool okSun = hourAngleForZenith(90.833, deg2rad(lat), decl, Hsun_deg);
  double sunrise = NAN, sunset = NAN;
  if (okSun) {
    sunrise = solarNoon - 4.0 * Hsun_deg;
    sunset = solarNoon + 4.0 * Hsun_deg;
  }

  // fajr and isha (twilight angles)
  double Hfajr_deg, Hisha_deg;
  bool okFajr = hourAngleForZenith(90.0 + 18.0, deg2rad(lat), decl, Hfajr_deg);
  bool okIsha = hourAngleForZenith(90.0 + 17.0, deg2rad(lat), decl, Hisha_deg);
  double fajr = okFajr ? (solarNoon - 4.0 * Hfajr_deg) : NAN;
  double isha = okIsha ? (solarNoon + 4.0 * Hisha_deg) : NAN;

  // dhuhr = solar noon (no refraction)
  double dhuhr = solarNoon;

  // asr: compute zenith where sun altitude = arctan(1/(factor + tan(|lat - decl|))), factor 1 or 2 (hanafi)
  double latRad = deg2rad(lat);
  double facteurAsr = (ecoleAsr() == 1) ? 2.0 : 1.0;
  double angle = atan(1.0 / (facteurAsr + fabs(tan(latRad - decl))));  // elevation in radians (approx)
  double asrZenith = 90.0 - rad2deg(angle);
  double Hasr_deg;
  bool okAsr = hourAngleForZenith(asrZenith, latRad, decl, Hasr_deg);
  double asr = okAsr ? (solarNoon + 4.0 * Hasr_deg) : NAN;

  // print results
  char buf[128];
  snprintf(buf, sizeof(buf), "Prayer times for %04u-%02u-%02u (lat=%.5f lon=%.5f tz=%d):", date.year(), date.month(), date.day(), lat, lon, tz);
  Serial.println(buf);
  Serial.printf("Fajr: %s\n", formatTimeFromMinutes(fajr).c_str());
  Serial.printf("Sunrise: %s\n", formatTimeFromMinutes(sunrise).c_str());
  Serial.printf("Dhuhr: %s\n", formatTimeFromMinutes(dhuhr).c_str());
  Serial.printf("Asr: %s\n", formatTimeFromMinutes(asr).c_str());
  Serial.printf("Maghrib (sunset): %s\n", formatTimeFromMinutes(sunset).c_str());
  Serial.printf("Isha: %s\n", formatTimeFromMinutes(isha).c_str());
}

// Compute prayer times into an array (minutes since midnight) and report tz used
// outTimes must be an array of 6 doubles
bool computePrayerTimesForDate(const DateTime &date, double outTimes[6], int &tzUsedMin, String &tzSource) {
  double lat, lon, acc;
  if (!loadStoredLocation(lat, lon, acc)) return false;
  int doy = dayOfYear(date);
  double decl, eqt;
  solarDeclinationAndEqtime(doy, decl, eqt);
  // L'offset est celui EN VIGUEUR LE JOUR DEMANDE, pas celui d'aujourd'hui :
  // la veille d'une bascule, les horaires de demain se calculent deja avec le
  // nouvel offset. On l'evalue a midi local de ce jour, donc toujours du bon
  // cote des 03:00 ou l'heure change.
  // Jusqu'a la 3.0.42 on lisait ici tz_offset_min, fige. Apres le 25 octobre,
  // tout boitier retombant sur ce calcul (hors ligne, ou Mawaqit trop vieux)
  // aurait sonne une heure trop tard : c'etait precisement le cas a proteger.
  prefs.begin("adhancfg", true);
  bool fuseauRegle = (prefs.getInt("tz_offset_min", 0x7fffffff) != 0x7fffffff);
  prefs.end();
  int tzMin;
  if (fuseauRegle) {
    DateTime midi(date.year(), date.month(), date.day(), 12, 0, 0);
    tzMin = offsetLocalMin(heureUtc(midi));
    tzUsedMin = tzMin;
    tzSource = "preference";
  } else {
    int tz = (int)round(lon / 15.0);
    tzMin = tz * 60;
    tzUsedMin = tzMin;
    tzSource = "estimate";
  }
  double solarNoon = 720.0 - 4.0 * lon - eqt + tzMin;
  double Hsun_deg;
  bool okSun = hourAngleForZenith(90.833, deg2rad(lat), decl, Hsun_deg);
  double sunrise = okSun ? solarNoon - 4.0 * Hsun_deg : NAN;
  double sunset = okSun ? solarNoon + 4.0 * Hsun_deg : NAN;
  double fajrAngle, ishaAngle;
  String calcMethod;
  getCalculationAngles(fajrAngle, ishaAngle, calcMethod);
  double Hfajr, Hisha;
  bool okF = hourAngleForZenith(90.0 + fajrAngle, deg2rad(lat), decl, Hfajr);
  bool okI = hourAngleForZenith(90.0 + ishaAngle, deg2rad(lat), decl, Hisha);
  double fajr = okF ? (solarNoon - 4.0 * Hfajr) : NAN;
  double isha = okI ? (solarNoon + 4.0 * Hisha) : NAN;
  double dhuhr = solarNoon;
  double latRad = deg2rad(lat);
  // [ECOLE] Facteur d'ombre de l'Asr : 1 standard, 2 hanafite (voir ecoleAsr).
  double facteurAsr = (ecoleAsr() == 1) ? 2.0 : 1.0;
  double angle = atan(1.0 / (facteurAsr + fabs(tan(latRad - decl))));
  double asrZenith = 90.0 - rad2deg(angle);
  double Hasr_deg;
  bool okAsr = hourAngleForZenith(asrZenith, latRad, decl, Hasr_deg);
  double asr = okAsr ? (solarNoon + 4.0 * Hasr_deg) : NAN;
  outTimes[0] = fajr;
  outTimes[1] = sunrise;
  outTimes[2] = dhuhr;
  outTimes[3] = asr;
  outTimes[4] = sunset;
  outTimes[5] = isha;
  // [HAUTE LAT 3.0.61] Avant les reglages fins : ils s'ajoutent a l'horaire
  // borne, comme chez Aladhan.
  appliquerRegleHauteLatitude(outTimes, fajrAngle, ishaAngle, regleHauteLatitude());

  // Apply user fine-tuning offsets (minutes) on calculated times too.
  prefs.begin("adhancfg", true);
  int offsets[6] = {
    prefs.getInt("mq_off_fajr", 0),
    prefs.getInt("mq_off_sunrise", 0),
    prefs.getInt("mq_off_dhuhr", 0),
    prefs.getInt("mq_off_asr", 0),
    prefs.getInt("mq_off_maghrib", 0),
    prefs.getInt("mq_off_isha", 0)
  };
  prefs.end();

  for (int i = 0; i < 6; i++) {
    if (!isnan(outTimes[i])) outTimes[i] += offsets[i];
  }
  return true;
}

// Determine adhan playback parameters for a prayer index.
// prayerIndex mapping in this firmware: 1=fajr,2=sunrise,3=dhuhr,4=asr,5=maghrib,6=isha
// Returns false for non-adhan entries (e.g., sunrise).
bool getPrayerPlaybackForIndex(int prayerIndex, int &trackToPlay, bool &playDuaaAfter) {
  // Sunrise is not an adhan.
  if (prayerIndex == 2) return false;

  prefs.begin("adhancfg", true);
  
  // Check if enabled
  bool enabled = true;
  if (prayerIndex == 1) enabled = prefs.getBool("ah_fajr_en", true);
  else if (prayerIndex == 3) enabled = prefs.getBool("ah_dhuhr_en", true);
  else if (prayerIndex == 4) enabled = prefs.getBool("ah_asr_en", true);
  else if (prayerIndex == 5) enabled = prefs.getBool("ah_magh_en", true);
  else if (prayerIndex == 6) enabled = prefs.getBool("ah_isha_en", true);
  
  if (!enabled) {
    prefs.end();
    return false;
  }

  // Defaults for backward compatibility.
  trackToPlay = (prayerIndex == 1) ? 3 : 2;
  playDuaaAfter = true;

  bool forceTrack1 = prefs.getBool("force_t1", forcePlayTrack1);

  if (forceTrack1) {
    trackToPlay = 2;
  } else {
    if (prayerIndex == 1) trackToPlay = prefs.getInt("ah_fajr_trk", 3);
    else if (prayerIndex == 3) trackToPlay = prefs.getInt("ah_dhuhr_trk", 2);
    else if (prayerIndex == 4) trackToPlay = prefs.getInt("ah_asr_trk", 2);
    else if (prayerIndex == 5) trackToPlay = prefs.getInt("ah_magh_trk", 2);
    else if (prayerIndex == 6) trackToPlay = prefs.getInt("ah_isha_trk", 2);
  }

  if (prayerIndex == 1) playDuaaAfter = prefs.getBool("ah_fajr_duaa", true);
  else if (prayerIndex == 3) playDuaaAfter = prefs.getBool("ah_dhuhr_duaa", true);
  else if (prayerIndex == 4) playDuaaAfter = prefs.getBool("ah_asr_duaa", true);
  else if (prayerIndex == 5) playDuaaAfter = prefs.getBool("ah_magh_duaa", true);
  else if (prayerIndex == 6) playDuaaAfter = prefs.getBool("ah_isha_duaa", true);

  prefs.end();

  trackToPlay = constrain(trackToPlay, 1, PISTE_MAX);
  return true;
}

// HTTP handler to return today's prayer times as JSON
void handlePrayerTimes() {
  if (!rtcPresent) {
    server.send(200, "application/json", "{\"error\":\"RTC missing\"}");
    return;
  }
  DateTime now = localNow();
  if (now.month() < 1 || now.month() > 12 || now.year() < 2020 || now.year() > 2100) {
    server.send(200, "application/json", "{\"error\":\"invalid RTC date\"}");
    return;
  }

  // PRIORITY: Check if Mawaqit times are stored and valid (synced < 25 hours ago)
  prefs.begin("adhancfg", true);
  String mq_fajr = prefs.getString("mq_fajr", "");
  String mq_sunrise = prefs.getString("mq_sunrise", "");
  String mq_dhuhr = prefs.getString("mq_dhuhr", "");
  String mq_asr = prefs.getString("mq_asr", "");
  String mq_maghrib = prefs.getString("mq_maghrib", "");
  String mq_isha = prefs.getString("mq_isha", "");
  unsigned long mq_sync_ts = prefs.getULong("mq_sync_ts", 0);
  prefs.end();

  // Check if Mawaqit times are fresh (synced < 25 hours ago)
  // [HEURE] mq_sync_ts est en UTC, « now » en heure locale : on compare de
  // l'UTC a de l'UTC, comme le fait deja le calcul de l'alarme. Sans ca, cette
  // page jugeait Mawaqit perime une a deux heures trop tot.
  unsigned long now_epoch = heureUtc(now).unixtime();
  unsigned long timeSinceSyncSec = (mq_sync_ts > 0 && now_epoch >= mq_sync_ts) ? (now_epoch - mq_sync_ts) : 999999UL;
  bool mawaqitValid = (mq_fajr.length() >= 5) && (mq_isha.length() >= 5) && (timeSinceSyncSec < 25UL * 3600UL);

  if (mawaqitValid) {
    Serial.printf("handlePrayerTimes: Returning MAWAQIT times (synced %lu sec ago = %.1f hours)\n", timeSinceSyncSec, timeSinceSyncSec / 3600.0);
    Serial.printf("  Fajr: %s  Dhuhr: %s  Maghrib: %s  Isha: %s\n", mq_fajr.c_str(), mq_dhuhr.c_str(), mq_maghrib.c_str(), mq_isha.c_str());
    String json = "{";
    json += "\"fajr\":\"" + mq_fajr + "\",";
    json += "\"sunrise\":\"" + mq_sunrise + "\",";
    json += "\"dhuhr\":\"" + mq_dhuhr + "\",";
    json += "\"asr\":\"" + mq_asr + "\",";
    json += "\"maghrib\":\"" + mq_maghrib + "\",";
    json += "\"isha\":\"" + mq_isha + "\",";
    json += "\"source\":\"mawaqit\"";
    json += "}";
    server.send(200, "application/json", json);
    return;
  }

  // Fallback: Return CALCULATED times
  Serial.printf("handlePrayerTimes: Returning CALCULATED times (Mawaqit age: %lu sec, valid: %s)\n", timeSinceSyncSec, mawaqitValid ? "yes" : "no");
  double times[6];
  int tzMin;
  String tzSrc;
  if (!computePrayerTimesForDate(now, times, tzMin, tzSrc)) {
    server.send(200, "application/json", "{\"error\":\"location missing\"}");
    return;
  }
  // build JSON manually
  char buf[512];
  const char *names[6] = { "fajr", "sunrise", "dhuhr", "asr", "maghrib", "isha" };
  String json = "{";
  for (int i = 0; i < 6; i++) {
    String t = formatTimeFromMinutes(times[i]);
    json += "\"" + String(names[i]) + "\":\"" + t + "\",";
  }
  // compute the next upcoming prayer (if possible) so UI can display it directly
  DateTime nextDt;
  int nextIdx = 0;
  if (computeNextPrayer(now, nextDt, nextIdx)) {
    char nbuf[32];
    snprintf(nbuf, sizeof(nbuf), "%02d:%02d", nextDt.hour(), nextDt.minute());
    char idxbuf[32];
    snprintf(idxbuf, sizeof(idxbuf), "\"next\":\"%s\",\"next_index\":%d,", nbuf, nextIdx);
    json += String(idxbuf);
  }
  char tzbuf[64];
  snprintf(tzbuf, sizeof(tzbuf), "\"tz_min\":%d,\"tz_source\":\"%s\",\"source\":\"calculated\"", tzMin, tzSrc.c_str());
  json += String(tzbuf);
  double fajrAngle, ishaAngle;
  String methodName;
  getCalculationAngles(fajrAngle, ishaAngle, methodName);
  json += ",\"calc_method\":\"" + methodName + "\",\"school\":" + String(ecoleAsr()) + ",\"high_lat\":" + String(regleHauteLatitude()) + ",\"fajr_angle\":" + String(fajrAngle, 1) + ",\"isha_angle\":" + String(ishaAngle, 1);
  json += "}";
  server.send(200, "application/json", json);
}

// Debug endpoint: dump runtime status and stored prefs for quick inspection
void handleDumpStatus() {
  Serial.println("HTTP GET /dump_status -> handler entered");
  Serial.print("WiFi connected: ");
  Serial.println(WiFi.isConnected() ? "yes" : "no");
  Serial.print("IP: ");
  Serial.println(WiFi.localIP().toString());
  prefs.begin("adhancfg", true);
  String lat = prefs.getString("lat", "");
  String lon = prefs.getString("lon", "");
  String acc = prefs.getString("acc", "");
  int tz = prefs.getInt("tz_offset_min", 0x7fffffff);
  String key = prefs.getString("geo_key", "");
  Serial.print("prefs: lat=");
  Serial.print(lat);
  Serial.print(" lon=");
  Serial.print(lon);
  Serial.print(" acc=");
  Serial.print(acc);
  Serial.print(" geo_key_len=");
  Serial.println((int)key.length());
  prefs.end();

  bool rtc_ok = rtcPresent;
  String rtc_time = "";
  if (rtc_ok) {
    DateTime now = localNow();
    char b[64];
    snprintf(b, sizeof(b), "%04u-%02u-%02u %02u:%02u:%02u", now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second());
    rtc_time = String(b);
  }

  String wifi_state = WiFi.isConnected() ? "connected" : "disconnected";
  String ip = WiFi.isConnected() ? WiFi.localIP().toString() : "";

  char out[1024];
  snprintf(out, sizeof(out), "{\"wifi\":\"%s\",\"ip\":\"%s\",\"rtc_ok\":%d,\"rtc\":\"%s\",\"lat\":\"%s\",\"lon\":\"%s\",\"acc\":\"%s\",\"tz\":%d,\"geo_key_len\":%d}",
           wifi_state.c_str(), ip.c_str(), rtc_ok ? 1 : 0, rtc_time.c_str(), lat.c_str(), lon.c_str(), acc.c_str(), (tz == 0x7fffffff ? -9999 : tz), (int)key.length());
  server.send(200, "application/json", String(out));
}

// ================================ HEURE ======================================
// Le RTC stocke l'heure UTC. Jusqu'a la 3.0.42 il stockait l'heure LOCALE, avec
// un offset fixe pousse par l'application : un boitier hors ligne se decalait
// donc d'une heure au changement d'octobre, et l'adhan partait a la mauvaise
// minute jusqu'a ce que quelqu'un rouvre l'application.
//
// Desormais : RTC en UTC, et l'offset est RECALCULE a chaque lecture a partir
// de la date. Un boitier qui n'a jamais de reseau reste juste.
//
// Deux preferences remplacent l'ancienne :
//   tz_std_min  offset NORMAL du lieu, en minutes (France metropolitaine : 60)
//   tz_dst_eu   appliquer la regle europeenne d'heure d'ete (France : oui)
// tz_offset_min reste ecrite pour que l'application actuelle continue de lire
// quelque chose de sense, mais plus rien ne s'en sert pour calculer l'heure.
//
// La Reunion (UTC+4, sans heure d'ete) tombe naturellement sur tz_dst_eu=false :
// son offset ne bouge jamais. Voir migrerRtcVersUtc() pour la deduction.

// Cache RAM : offsetLocalMin() est appele dans loop(), on ne va pas ouvrir la
// NVS a chaque tour. chargerFuseau() le rafraichit apres toute ecriture.
static int  g_tzStdMin = 60;
static bool g_tzDstEu  = true;

static int joursDansMois(int annee, int mois) {
  static const int d[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
  if (mois < 1 || mois > 12) return 30;
  if (mois == 2 && ((annee % 4 == 0 && annee % 100 != 0) || annee % 400 == 0)) return 29;
  return d[mois - 1];
}

// Jour de la semaine par la methode de Sakamoto. 0 = dimanche.
static int jourSemaine(int annee, int mois, int jour) {
  static const int t[12] = {0,3,2,5,0,3,5,1,4,6,2,4};
  if (mois < 3) annee -= 1;
  return (annee + annee/4 - annee/100 + annee/400 + t[mois - 1] + jour) % 7;
}

// Quantieme du dernier dimanche du mois : on part du dernier jour et on remonte.
int dernierDimancheDuMois(int annee, int mois) {
  int j = joursDansMois(annee, mois);
  while (j > 1 && jourSemaine(annee, mois, j) != 0) j--;
  return j;
}

// Regle europeenne (directive 2000/84/CE) : l'heure d'ete court du dernier
// dimanche de mars a 01:00 UTC au dernier dimanche d'octobre a 01:00 UTC.
// L'heure passee ici DOIT etre de l'UTC : c'est ce qui rend la bascule
// simultanee dans toute l'Union, et ce qui evite l'heure ambigue de 2 h a 3 h.
bool heureEteEurope(const DateTime &utc) {
  int a = utc.year(), m = utc.month(), j = utc.day();
  if (a < 2020 || a > 2100) return false;      // date aberrante : pas d'heure d'ete
  if (m < 3 || m > 10) return false;           // novembre a fevrier : hiver
  if (m > 3 && m < 10) return true;            // avril a septembre : ete
  int bascule = dernierDimancheDuMois(a, m);
  if (m == 3) {
    if (j > bascule) return true;
    if (j < bascule) return false;
    return utc.hour() >= 1;
  }
  // octobre
  if (j < bascule) return true;
  if (j > bascule) return false;
  return utc.hour() < 1;
}

// Minutes a AJOUTER a l'UTC pour obtenir l'heure locale.
// France : +60 en hiver, +120 en ete.
int offsetLocalMin(const DateTime &utc) {
  if (g_tzDstEu && heureEteEurope(utc)) return g_tzStdMin + 60;
  return g_tzStdMin;
}

// L'heure d'ete s'applique-t-elle vraiment ici ? Un boitier a La Reunion
// traverse mars et octobre sans que rien ne bouge.
bool heureEteActive(const DateTime &utc) {
  return g_tzDstEu && heureEteEurope(utc);
}

DateTime heureLocale(const DateTime &utc) {
  return utc + TimeSpan((int32_t)offsetLocalMin(utc) * 60);
}

// Local -> UTC. L'offset a retrancher est celui en vigueur A CET INSTANT-LA,
// pas maintenant : une passe d'approximation suffit, les deux ne different que
// dans la fenetre d'une heure autour d'une bascule.
DateTime heureUtc(const DateTime &local) {
  DateTime approx = local - TimeSpan((int32_t)offsetLocalMin(local) * 60);
  return local - TimeSpan((int32_t)offsetLocalMin(approx) * 60);
}

// Heure locale courante. C'est ELLE que doit lire tout ce qui parle a l'usager
// ou compare des horaires de priere ; rtc.now() ne rend plus que de l'UTC.
DateTime localNow() {
  DateTime utc = rtc.now();
  return heureLocale(utc);
}

// [3.0.56] L'application ne pousse qu'un offset (+60 a Alger comme a Paris en
// hiver) : on en deduisait « France, heure d'ete europeenne ». En Algerie, en
// Tunisie, au Maroc ou en Afrique de l'Ouest et centrale (UTC+1 sans heure
// d'ete), le boitier avancait donc d'une heure de fin mars a fin octobre
// (signale par Adel depuis l'Algerie le 10/10/2026). La position enregistree
// tranche : l'heure d'ete europeenne ne s'applique qu'en Europe (et aux
// Canaries / Madere). Sans position connue, on garde l'ancien comportement.
bool regleEuropeenneIci() {
  double lat, lon, acc;
  if (!loadStoredLocation(lat, lon, acc)) return true;
  if (lat >= 27.0 && lat <= 33.5 && lon >= -18.5 && lon <= -13.0) return true;   // Canaries, Madere
  if (lat < 34.4) return false;                                                     // Afrique, sud de la Mediterranee
  // Rive sud de la Mediterranee au-dessus de 34,4° : Maroc du nord, Algerie,
  // Tunisie. L'Espagne en face est au-dela de 36° a l'ouest de -1°, au-dela
  // de 37,4° a l'est (Baleares, Sardaigne, Sicile plus au nord ou plus a l'est).
  if (lon < -1.0 && lat < 36.0) return false;
  if (lon >= -1.0 && lon <= 11.9 && lat < 37.4) return false;
  return true;
}

void chargerFuseau() {
  prefs.begin("adhancfg", true);
  int  std = prefs.getInt("tz_std_min", 0x7fffffff);
  bool dst = prefs.getBool("tz_dst_eu", true);
  if (std == 0x7fffffff) {            // avant migration : on retombe sur l'ancien
    std = prefs.getInt("tz_offset_min", 60);
    dst = false;                      // offset fige, comportement d'avant
  }
  prefs.end();
  if (dst && !regleEuropeenneIci()) {
    dst = false;
    Serial.println("[HEURE] position hors d'Europe : pas d'heure d'ete europeenne");
  }
  g_tzStdMin = std;
  g_tzDstEu  = dst;
  Serial.printf("[HEURE] fuseau : standard %+d min, heure d'ete europeenne %s\n",
                g_tzStdMin, g_tzDstEu ? "oui" : "non");
}

// Migration des boitiers deja en circulation, dont le RTC porte l'heure LOCALE.
// Executee une seule fois, gardee par rtc_en_utc. Elle fonctionne HORS LIGNE :
// l'ancien offset stocke est exactement celui qui avait ete ajoute a l'UTC au
// moment ou le RTC a ete regle, donc le retrancher redonne l'UTC.
void migrerRtcVersUtc() {
  if (!rtcPresent) return;
  prefs.begin("adhancfg", true);
  bool dejaUtc      = prefs.getBool("rtc_en_utc", false);
  bool fuseauDeduit = (prefs.getInt("tz_std_min", 0x7fffffff) != 0x7fffffff);
  int  ancien       = prefs.getInt("tz_offset_min", 0x7fffffff);
  prefs.end();
  // Deux choses independantes : deduire le reglage de fuseau, et convertir le
  // RTC. Chacune ne se fait qu'une fois, mais SEPAREMENT : si NTP passait un
  // jour avant nous (il pose rtc_en_utc lui-meme), le fuseau serait quand meme
  // deduit, au lieu de rester fige sur l'ancien offset avec l'heure d'ete
  // desactivee - silencieusement, pour toujours.
  if (dejaUtc && fuseauDeduit) { chargerFuseau(); return; }

  DateTime avant = rtc.now();
  bool datePlausible = (avant.year() >= 2020 && avant.year() <= 2100);
  int applique = (ancien == 0x7fffffff) ? 0 : ancien;

  // Deduire le nouveau reglage de l'ancien offset fixe.
  //   +60  -> France en hiver (ou zone CET) : heure d'ete europeenne
  //   +120 -> France en ete SI on est bien dans la periode d'ete ; sinon c'est
  //           une vraie zone UTC+2 fixe, on n'y touche pas
  //   autre-> offset fixe, pas d'heure d'ete (La Reunion, etc.)
  // L'UTC de reference : si le RTC est deja en UTC, le lire tel quel ; sinon
  // retrancher l'ancien offset, celui-la meme qui avait ete ajoute.
  DateTime utcApprox = !datePlausible ? avant
                     : (dejaUtc ? avant : (avant - TimeSpan((int32_t)applique * 60)));

  prefs.begin("adhancfg", false);
  if (!fuseauDeduit) {
    int  std; bool dstEu;
    if (applique == 60) {
      std = 60; dstEu = true;
    } else if (applique == 120 && datePlausible && heureEteEurope(utcApprox)) {
      std = 60; dstEu = true;
    } else {
      std = applique; dstEu = false;
    }
    prefs.putInt("tz_std_min", std);
    prefs.putBool("tz_dst_eu", dstEu);
  }
  if (!dejaUtc) {
    if (datePlausible && applique != 0) {
      rtc.adjust(avant - TimeSpan((int32_t)applique * 60));
    }
    prefs.putBool("rtc_en_utc", true);
  }
  prefs.end();

  DateTime apres = rtc.now();
  Serial.printf("[HEURE] Migration RTC local -> UTC : %04u-%02u-%02u %02u:%02u -> %04u-%02u-%02u %02u:%02u "
                "(ancien offset %+d min)\n",
                avant.year(), avant.month(), avant.day(), avant.hour(), avant.minute(),
                apres.year(), apres.month(), apres.day(), apres.hour(), apres.minute(), applique);
  chargerFuseau();
}
// ============================== fin HEURE ====================================

// ---------------- Alarme du RTC RX-8025T (acces registres I2C, alarme quotidienne) ----------------
static inline uint8_t decToBcd(uint8_t val) {
  return ((val / 10) << 4) | (val % 10);
}
static inline uint8_t bcdToDec(uint8_t val) {
  return ((val >> 4) * 10) + (val & 0x0F);
}

// [V3] Acces registres RTC RX-8025T (addr 0x32)
void rtcWriteReg(uint8_t reg, uint8_t value) {
  RX8025T::writeReg(reg, value);   // [V3] RX-8025T @0x32
}

uint8_t rtcReadReg(uint8_t reg) {
  return RX8025T::readReg(reg);    // [V3] RX-8025T @0x32
}

// [V3] Efface le flag alarme AF (reg 0x0E bit3) du RX-8025T.
void rtcClearAlarmFlags() {
  uint8_t f = rtcReadReg(RX_REG_FLAG);
  rtcWriteReg(RX_REG_FLAG, f & ~RX_FLAG_AF);
}

// [V3] Active l'interruption alarme (AIE, reg 0x0F bit3) du RX-8025T.
void rtcEnableAlarmInterrupt() {
  rtcClearAlarmFlags();
  uint8_t c = rtcReadReg(RX_REG_CTRL);
  rtcWriteReg(RX_REG_CTRL, c | RX_CTRL_AIE);
}

// [V3] Coupe l'alarme RX-8025T.
void rtcDisableAlarms() {
  uint8_t c = rtcReadReg(RX_REG_CTRL);
  rtcWriteReg(RX_REG_CTRL, c & ~RX_CTRL_AIE);
  rtcClearAlarmFlags();
}

// [V3] Alarme quotidienne hh:mm sur RX-8025T :
//   0x08 = minute (AE=0), 0x09 = heure (AE=0), 0x0A = AE=1 (jour ignore).
//   WADA=1 (mode jour-du-mois) pour que 0x0A soit bien "jour" et non "semaine".
bool rtcSetAlarmDaily(uint8_t hour, uint8_t minute) {
  if (hour > 23 || minute > 59) return false;
  uint8_t ext = rtcReadReg(RX_REG_EXT);
  rtcWriteReg(RX_REG_EXT, ext | RX_EXT_WADA);
  rtcWriteReg(RX_REG_ALMIN, rxDecToBcd(minute) & 0x7F);
  rtcWriteReg(RX_REG_ALHR,  rxDecToBcd(hour)   & 0x3F);
  rtcWriteReg(RX_REG_ALWD,  RX_ALARM_AE);
  rtcEnableAlarmInterrupt();
  return true;
}

// ---------------- I2C diagnostics helpers ----------------
void scanI2CBusAndReport() {
  Serial.println("I2C bus scan start...");
  uint8_t found = 0;
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    uint8_t err = Wire.endTransmission();
    if (err == 0) {
      Serial.printf("I2C device found at 0x%02X\n", addr);
      found++;
    }
  }
  if (found == 0) {
    Serial.println("I2C scan done: no devices found");
  } else {
    Serial.printf("I2C scan done: %u device(s) found\n", found);
  }
}

void probeIP5306() {
  // Adresses I2C possibles de l IP5306 sur le bus Wire (partage avec le RTC)
  const uint8_t ip5306Addrs[] = { 0x74, 0x75, 0x76, 0x77 };
  bool found = false;
  for (int i = 0; i < 4; i++) {
    Wire.beginTransmission(ip5306Addrs[i]);
    uint8_t err = Wire.endTransmission();
    if (err == 0) {
      Serial.printf("IP5306 probe: detected at 0x%02X (I2C communication OK!)\n", ip5306Addrs[i]);
      found = true;
      break;
    }
  }
  if (!found) {
    Serial.println("IP5306 probe: not detected at 0x74/0x75/0x76/0x77");
    Serial.println("Check: GPIO8/9 bridged to GPIO4/5, pullups, power, and connections.");
  }
}

// Interruption sur la broche /INT du RTC
void IRAM_ATTR rtc_isr() {
  rtcAlarmFlag = true;
}

// Compute the next prayer time (DateTime) and index (1..6) from now
// Returns true if found and fills nextDt and idx
bool computeNextPrayer(const DateTime &now, DateTime &nextDt, int &idx) {
  if (now.month() < 1 || now.month() > 12 || now.year() < 2020 || now.year() > 2100) return false;
  // 1) Prefer fresh stored Mawaqit times when available (already offset-adjusted at sync time).
  prefs.begin("adhancfg", true);
  String mq[6] = {
    prefs.getString("mq_fajr", ""),
    prefs.getString("mq_sunrise", ""),
    prefs.getString("mq_dhuhr", ""),
    prefs.getString("mq_asr", ""),
    prefs.getString("mq_maghrib", ""),
    prefs.getString("mq_isha", "")
  };
  unsigned long mq_sync_ts = prefs.getULong("mq_sync_ts", 0);
  prefs.end();

  // « now » est une heure LOCALE : son unixtime() est decale du fuseau. Or
  // mq_sync_ts a ete ecrit depuis rtc.now(), donc en UTC. Sans cette
  // conversion, la fraicheur des horaires Mawaqit serait surestimee d'une a
  // deux heures - assez pour garder une journee de retard en usage reel.
  unsigned long now_epoch = heureUtc(now).unixtime();
  unsigned long age_sec = (mq_sync_ts > 0 && now_epoch >= mq_sync_ts) ? (now_epoch - mq_sync_ts) : 999999UL;
  bool mqValid = (mq[0].length() >= 5) && (mq[5].length() >= 5) && (age_sec < 25UL * 3600UL);

  auto parseHHMM = [&](const String &t, int &h, int &m) -> bool {
    if (t.length() < 5) return false;
    h = t.substring(0, 2).toInt();
    m = t.substring(3, 5).toInt();
    return (h >= 0 && h < 24 && m >= 0 && m < 60);
  };

  if (mqValid) {
    for (int i = 0; i < 6; i++) {
      int h = 0, m = 0;
      if (!parseHHMM(mq[i], h, m)) continue;
      DateTime cand(now.year(), now.month(), now.day(), h, m, 0);
      if (cand.unixtime() > now.unixtime() + 5) {
        nextDt = cand;
        idx = i + 1;
        return true;
      }
    }
    // if all today's times are past, use tomorrow's first valid Mawaqit time
    for (int i = 0; i < 6; i++) {
      int h = 0, m = 0;
      if (!parseHHMM(mq[i], h, m)) continue;
      DateTime tomorrow = now + TimeSpan(1, 0, 0, 0);
      nextDt = DateTime(tomorrow.year(), tomorrow.month(), tomorrow.day(), h, m, 0);
      idx = i + 1;
      return true;
    }
  }

  // 2) Horaires calcules (reglages fins compris), en minutes depuis minuit du
  // jour concerne. [HAUTE LAT 3.0.61] Un Isha apres minuit depasse 1440 : il
  // sonne le lendemain. Jusqu'a la 3.0.60, (candMin / 60) % 24 le ramenait a
  // 01:07 du jour meme, deja passe le soir : la box enchainait Maghrib puis le
  // lever du lendemain, et l'Isha affiche par l'app n'etait jamais joue (Paris
  // en MWL : 68 nuits par an). On regarde la veille (son Isha peut tomber cette
  // nuit), aujourd'hui et demain, et on garde l'horaire a venir le plus proche.
  bool trouve = false;
  for (int k = -1; k <= 1; k++) {
    const DateTime jour = (k < 0) ? now - TimeSpan(1, 0, 0, 0) : now + TimeSpan(k, 0, 0, 0);
    double t[6];
    int tzDummy = 0;
    String tzSrc;
    if (!computePrayerTimesForDate(jour, t, tzDummy, tzSrc)) return false;
    const DateTime minuit(jour.year(), jour.month(), jour.day(), 0, 0, 0);
    for (int i = 0; i < 6; i++) {
      if (isnan(t[i])) continue;
      const DateTime cand = minuit + TimeSpan((int32_t)round(t[i]) * 60);   // arrondi a la minute
      if (cand.unixtime() > now.unixtime() + 5   // petite marge, comme avant
          && (!trouve || cand.unixtime() < nextDt.unixtime())) {
        nextDt = cand;
        idx = i + 1;
        trouve = true;
      }
    }
  }
  return trouve;
}

// Schedule next prayer alarm: computes next prayer, programs Alarm2 daily at that hh:mm
void scheduleNextPrayerAlarm(uint8_t appelant) {
  if (!rtcPresent) return;
  DateTime now = localNow();
  if (appelant < N_APPELANTS) { g_reprogN[appelant]++; g_reprogQuand[appelant] = now.unixtime(); }
  // Guard against corrupt RTC data (I2C bus issue) to avoid out-of-bounds crash in dayOfYear()
  if (now.month() < 1 || now.month() > 12 || now.day() < 1 || now.day() > 31 || now.year() < 2020 || now.year() > 2100) {
    Serial.printf("scheduleNextPrayerAlarm: invalid RTC date %04u-%02u-%02u, skipping\n", now.year(), now.month(), now.day());
    return;
  }
  if (garderPriereEchue(now, appelant)) return;   // [SAUT 3.0.60]
  if (rearmerPriereEchue(now, appelant)) return;  // [SAUT 3.0.60] apres un redemarrage
  DateTime nextDt;
  int idx;
  if (computeNextPrayer(now, nextDt, idx)) {
    scheduledPrayerIndex = idx;
    scheduledPrayerTime = nextDt;            // horaire de priere : heure LOCALE
    g_alarmeTest = false;
    // Mais la puce RTC compte en UTC : son alarme materielle doit etre
    // programmee a l'heure UTC correspondante, sinon elle sonne avec l'ecart
    // du fuseau. C'est le seul endroit ou la conversion est indispensable.
    DateTime nextUtc = heureUtc(nextDt);
    rtcSetAlarmDaily(nextUtc.hour(), nextUtc.minute());
    // Also schedule a software fallback alarm based on millis() to ensure
    // the prayer triggers even if the RTC interrupt/flag is missed.
    unsigned long deltaSec = 0;
    // [HEURE D'ETE 3.0.60] Delai compte en UTC, pas en heure locale : a cheval
    // sur un changement d'heure, l'ecart local se trompait d'une heure et le
    // secours sonnait le Fajr une heure trop tot (puis le vrai etait un doublon).
    uint32_t nowUnix = rtc.now().unixtime();
    uint32_t nextUnix = nextUtc.unixtime();
    if (nextUnix > nowUnix) deltaSec = nextUnix - nowUnix;
    if (deltaSec > 0 && deltaSec < (7UL * 24UL * 3600UL)) {
      // convert to ms, guard overflow
      unsigned long deltaMs = (unsigned long)deltaSec * 1000UL;
      softwareAlarmAt = millis() + deltaMs;
      Serial.printf("Alarme priere %d le %04u-%02u-%02u a %02d:%02d locale (%02u:%02u UTC, dans %lu s, secours logiciel arme)\n", idx, nextDt.year(), nextDt.month(), nextDt.day(), nextDt.hour(), nextDt.minute(), nextUtc.hour(), nextUtc.minute(), deltaSec);
    } else {
      softwareAlarmAt = 0;
      Serial.printf("Alarme priere %d le %04u-%02u-%02u a %02d:%02d locale (%02u:%02u UTC, sans secours logiciel)\n", idx, nextDt.year(), nextDt.month(), nextDt.day(), nextDt.hour(), nextDt.minute(), nextUtc.hour(), nextUtc.minute());
    }
  } else {
    scheduledPrayerIndex = 0;
    softwareAlarmAt = 0;
    Serial.println("Could not compute next prayer to schedule alarm.");
  }
}

// Reinitialise la SD (utile si la carte etait absente au boot)
bool tryReinitSD(int retries = 2) {
  for (int i = 0; i < retries; i++) {
    Serial.printf("[SD] Tentative reinit (%d/%d)\n", i + 1, retries);
    if (audio.begin()) {
      audio.demarrerPompe();
      prefs.begin("adhancfg", true);
      int storedVol = constrain(prefs.getInt("volume", 20), 0, 30);
      prefs.end();
      audio.volume(storedVol);
      return true;
    }
    delay(250);
  }
  Serial.println("[SD] Reinit echouee");
  return false;
}

// Lance la lecture d'un track (1-based, /mp3/NNNN.mp3)
bool playTrack(int track) {
  if (!audio.sdOk()) {
    Serial.println("[Audio] SD non disponible, tentative reinit...");
    if (!tryReinitSD(2)) {
      Serial.println("[Audio] Lecture impossible : SD indisponible");
      return false;
    }
  }
  Serial.printf("[Audio] Lecture track %d\n", track);
  if (!audio.playTrackNum(track)) {
    Serial.printf("[Audio] piste %d introuvable sur la carte\n", track);
    return false;
  }
  isPlaying = true;

  // [POMPE 3.0.55] 800 ms pour ne pas couper le debut de l'adhan : la tache de
  // pompe remplit le DMA pendant ce temps, loop() n'a qu'a attendre.
  delay(800);
  return true;
}

// [ADHAN] Joue l'adhan d'une priere sans JAMAIS laisser le silence. La piste
// choisie peut manquer : muezzin du catalogue pas encore telecharge (boite
// hors ligne depuis le choix), fichier efface, SD remplacee. Avant 3.0.46,
// playTrack() echouait et rien ne sonnait. Ordre de repli : l'adhan d'origine
// de la priere (3 = Fajr, avec « as-salatu khayrun mina n-nawm » ; 2 pour les
// autres), puis tout adhan d'origine present. Le 3 n'est jamais un repli hors
// Fajr : sa formule n'appartient qu'a l'aube. Rend la piste jouee, 0 si aucune.
int jouerAdhan(int track, bool fajr) {
  // [BRUIT BLANC] L'adhan passe devant ; bruitTick() relancera l'ocean apres lui.
  if (audio.estBruit()) g_bruitReprise = millis() | 1;
  if (track >= 2 && playTrack(track)) return track;
  // [3.0.59] Refus faute de RAM DMA : un telechargement en cours la rend en
  // une seconde environ (playPath le fait abandonner). On redonne sa chance a
  // la MEME piste avant tout repli : sinon Fajr partait sur l'adhan ordinaire,
  // sans « as-salatu khayrun mina n-nawm » (essai du 21/10/2026, 7 h 51).
  for (int essai = 0; essai < 3 && g_ramAudioManque && track >= 2; essai++) {
    delay(1000);
    g_ramAudioManque = false;
    if (playTrack(track)) return track;
  }
  const int defaut = fajr ? 3 : 2;
  Serial.printf("[ADHAN] piste %d absente -> repli sur %d\n", track, defaut);
  if (track != defaut && playTrack(defaut)) return defaut;
  for (int t = 2; t <= 6; t++) {
    if (t == track || t == defaut || (t == 3 && !fajr)) continue;
    if (playTrack(t)) return t;
  }
  Serial.println("[ADHAN] aucun adhan sur la carte");
  return 0;
}

// ── [JOURNAL 3.0.60] Journal des adhans, garde en flash ─────────────────────
// Le 21/10/2026, le Fajr de la box d'Adel n'a pas sonne. La cause du dernier
// redemarrage vit en memoire RTC (miette, esp_reset_reason) : le debranchement
// qui a suivi l'a effacee, et on n'a pu que la deduire. Ce journal est ecrit en
// NVS et survit a un debranchement : chaque demarrage et sa cause, chaque
// alarme de priere avec la RAM libre a cet instant et ce qui tournait, puis ce
// qu'elle a donne. Les JOURNAL_N derniers evenements, lus par GET /api/journal
// (lecture seule : ne touche pas a la lecture, contrairement a /api/diag).
// REGLE : rien n'est ecrit pendant qu'un adhan joue. Une ecriture flash gele
// les deux coeurs (bien plus longtemps si la NVS doit effacer une page) : on
// note avant d'ouvrir le son et apres l'avoir arrete, jamais entre les deux.
// Espace NVS a part (« journal ») : une ecriture ratee n'y touche aucun reglage.
enum : uint8_t {
  J_DEMARRAGE = 1,  // code = esp_reset_reason()
  J_ALARME,         // l'alarme part, AVANT d'ouvrir le son ; code = J_ACT_* en cours
  J_RIEN,           // aucun adhan lance ; code 1 = faute de RAM, 0 = pas de fichier
  J_RAM,            // RAM audio insuffisante : redemarrage pour le rejouer
  J_RATTRAPAGE,     // rejoue au demarrage apres J_RAM (ecrit avant d'ouvrir le son)
  J_FIN,            // adhan alle au bout
  J_COUPE,          // adhan arrete avant la fin ; code = J_C_*
  J_HEURE,          // alarme ignoree : heure non fiable
  J_DOUBLON,        // priere deja jouee aujourd'hui
  J_DESACTIVEE,     // adhan coupe pour cette priere dans l'application
  J_GARDEE,         // [SAUT 3.0.60] reprogrammation juste apres l'heure : priere gardee
};
enum : uint8_t { J_ACT_SYNCHRO = 1, J_ACT_SDTEST = 2, J_ACT_LECTURE = 4 };
enum : uint8_t { J_C_AUTRE = 0, J_C_APPLI, J_C_BOUTON, J_C_MQTT, J_C_DIAG, J_C_BANC,
                 J_C_CONSOLE, J_C_MESURE, J_C_REMPLACE, J_C_DECODEUR };
struct EvtJournal {     // 20 octets
  uint32_t quand;       // heure locale (unix), 0 = inconnue
  uint32_t dma;         // RAM DMA interne libre, la mesure de dimensionnerCoussin()
  uint32_t bloc;        // plus grand bloc DMA libre : l'emiettement
  uint16_t secondes;    // FIN / COUPE : duree jouee
  uint8_t  type, priere, piste, code, pct;
  uint8_t  heure;       // 2 sure (NTP), 1 approchee (RTC), 0 inconnue
};
#define JOURNAL_N 24
static uint8_t  g_jIdx = 0;      // priere dont l'adhan joue (0 = aucun)
static uint8_t  g_jPiste = 0;
static uint32_t g_jDebut = 0;    // millis() du lancement

static void journal(uint8_t type, uint8_t priere = 0, uint8_t piste = 0, uint8_t code = 0,
                    uint16_t secondes = 0, uint8_t pct = 0) {
  const uint32_t caps = MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  EvtJournal e = {};
  if (rtcPresent) {
    DateTime t = localNow();
    if (t.year() >= 2020 && t.year() <= 2100) e.quand = t.unixtime();
  }
  e.dma = (uint32_t)heap_caps_get_free_size(caps);
  e.bloc = (uint32_t)heap_caps_get_largest_free_block(caps);
  e.secondes = secondes;
  e.type = type; e.priere = priere; e.piste = piste; e.code = code; e.pct = pct;
  e.heure = _timeTrusted ? 2 : (_timeApprox ? 1 : 0);
  Preferences j;
  if (!j.begin("journal", false)) return;
  const uint8_t n = j.getUChar("n", 0) % JOURNAL_N;
  char cle[6];
  snprintf(cle, sizeof(cle), "e%u", (unsigned)n);
  j.putBytes(cle, &e, sizeof(e));
  j.putUChar("n", (uint8_t)((n + 1) % JOURNAL_N));
  j.end();
}

static uint8_t codeCoupure(const char *c) {
  if (!c) return J_C_AUTRE;
  if (!strcmp(c, "application")) return J_C_APPLI;
  if (!strcmp(c, "bouton tactile")) return J_C_BOUTON;
  if (!strcmp(c, "MQTT")) return J_C_MQTT;
  if (!strcmp(c, "diagnostic")) return J_C_DIAG;
  if (!strcmp(c, "banc")) return J_C_BANC;
  if (!strcmp(c, "console serie")) return J_C_CONSOLE;
  if (!strcmp(c, "mesure")) return J_C_MESURE;
  return J_C_AUTRE;
}

// Le fichier qui vient de s'arreter est-il l'adhan suivi ? Sinon une autre
// lecture l'avait remplace entre-temps (playPath arrete sans stopPlay).
static bool estAdhanSuivi(const char *fichier) {
  char p[16];
  snprintf(p, sizeof(p), "/mp3/%04u.mp3", (unsigned)g_jPiste);
  return fichier && strcasecmp(fichier, p) == 0;
}

static void journalDebutAdhan(int priere, int piste) {
  if (piste <= 0) return;
  g_jIdx = (uint8_t)priere; g_jPiste = (uint8_t)piste; g_jDebut = millis();
}

// Fin de l'adhan suivi, une seule ligne, le son deja arrete. Remplace : la
// duree ne veut rien dire (on l'apprend a la fin de l'autre lecture).
static void journalFinAdhan(uint8_t type, uint8_t code) {
  if (!g_jIdx) return;
  uint32_t s = (millis() - g_jDebut) / 1000;
  if (code == J_C_REMPLACE) s = 0;
  journal(type, g_jIdx, g_jPiste, code, s > 65535 ? 65535 : (uint16_t)s,
          code == J_C_REMPLACE ? 0 : g_coupure.positionPct);
  g_jIdx = 0;
}

// Au demarrage : la cause, et la miette d'un redemarrage anormal, recopiee en
// flash (en memoire RTC, un debranchement l'effacerait).
static void journalDemarrage() {
  const esp_reset_reason_t r = esp_reset_reason();
  journal(J_DEMARRAGE, 0, 0, (uint8_t)r);
  if (g_mietteAvant[0] && r != ESP_RST_POWERON) {
    Preferences j;
    if (j.begin("journal", false)) {
      j.putString("m", g_mietteAvant);
      j.putUInt("mi", g_mietteAvantInfo);
      j.putUChar("mr", (uint8_t)r);
      j.putUChar("mn", j.getUChar("n", 0));   // rang du demarrage concerne
      j.end();
    }
  }
}

// [SAUT 3.0.60] Une priere dont l'heure vient de passer, mais que loop() n'a
// pas encore declenchee, ne doit pas etre remplacee par la suivante. Sans ce
// garde-fou, tout ce qui reprogramme l'alarme dans ces quelques secondes la
// faisait sauter SANS UN SON ni une trace : l'application qui remet la box a
// l'heure du telephone (toutes les 10 min quand elle est ouverte), le NTP, un
// changement de position, de fuseau ou d'horaires. Prouve le 21/10/2026 sur la
// box d'Adel : Maghrib de 19 h 12 saute sans aucune ligne au journal, puis un
// recalage 5 s apres une alarme de test l'envoie directement a l'Isha.
// On la garde programmee (dans le passe) : loop() la declenche au tour
// suivant, et la protection anti-doublon (last_trig_*) empeche de la rejouer.
// Couvre aussi les 5 s AVANT l'heure : computeNextPrayer() ignore une priere a
// moins de 5 s (marge « > now + 5 »), ce qui faisait sauter l'Isha de 20 h 15
// le 21/10/2026 a une reprogrammation tombee dans ces 5 s.
bool garderPriereEchue(const DateTime &now, uint8_t appelant) {
  if (scheduledPrayerIndex <= 0) return false;
  const uint32_t n = now.unixtime(), p = scheduledPrayerTime.unixtime();
  if (p > n + 5) return false;                     // encore loin : on recalcule
  if (n > p && n - p > 10UL * 60UL) return false;  // trop ancienne : on passe
  if (g_declencheIdx == scheduledPrayerIndex && g_declencheA == p) return false;   // deja declenchee (temoin RAM)
  // [SAUT 3.0.60] La priere gardee doit encore etre la bonne sous les reglages
  // du moment. A l'association, l'appli envoie la position puis le fuseau : une
  // priere calculee dans l'ancien cadran (UTC, sortie d'usine) tombait dans la
  // fenetre une fois l'heure avancee de 1 ou 2 h, partait aussitot, et la vraie
  // etait ensuite sautee comme doublon. Une alarme de test n'est pas calculee.
  if (!g_alarmeTest) {
    DateTime chk;
    int ci = 0;
    if (!computeNextPrayer(DateTime(p - 60UL), chk, ci) || chk.unixtime() != p || ci != scheduledPrayerIndex) return false;
  }
  Preferences c;
  if (!c.begin("adhancfg", true)) return false;
  const bool deja = c.getInt("last_trig_idx", 0) == scheduledPrayerIndex
                 && c.getInt("last_trig_day", 0) == scheduledPrayerTime.day()
                 && c.getInt("last_trig_mon", 0) == scheduledPrayerTime.month()
                 && c.getInt("last_trig_yr", 0) == scheduledPrayerTime.year();
  c.end();
  if (deja) return false;
  static uint32_t notee = 0;   // une ligne de journal par priere, pas une par appel
  if (notee != p) {
    notee = p;
    if (scheduledPrayerIndex != 2) journal(J_GARDEE, scheduledPrayerIndex, 0, appelant);
  }
  Serial.printf("[SAUT] Priere %d de %02d:%02d pas encore jouee : gardee\n",
                scheduledPrayerIndex, scheduledPrayerTime.hour(), scheduledPrayerTime.minute());
  return true;
}

// [SAUT 3.0.60] Rien n'est programme (demarrage) : une priere passee depuis
// moins de 10 min et jamais declenchee est re-armee, loop() la joue par le
// sondage de l'heure. Sans ca, un redemarrage dans cette fenetre la perdait en
// silence : scheduledPrayerIndex vaut 0, la garde n'a rien a garder, et
// computeNextPrayer() prend la suivante (piste serieuse pour l'Asr du
// 21/10/2026 : redemarrage logiciel pendant la synchro). Heure SURE seulement :
// une heure restauree approximative pourrait rejouer a tort.
bool rearmerPriereEchue(const DateTime &now, uint8_t appelant) {
  if (scheduledPrayerIndex > 0 || !_timeTrusted) return false;
  DateTime cand;
  int idx = 0;
  if (!computeNextPrayer(DateTime(now.unixtime() - 605UL), cand, idx)) return false;
  const uint32_t n = now.unixtime(), p = cand.unixtime();
  if (p > n + 5 || idx == 2) return false;
  if (g_declencheIdx == idx && g_declencheA == p) return false;
  Preferences c;
  if (!c.begin("adhancfg", true)) return false;
  const bool deja = c.getInt("last_trig_idx", 0) == idx && c.getInt("last_trig_day", 0) == cand.day()
                 && c.getInt("last_trig_mon", 0) == cand.month() && c.getInt("last_trig_yr", 0) == cand.year();
  c.end();
  if (deja) return false;
  scheduledPrayerIndex = idx;
  scheduledPrayerTime = cand;
  g_alarmeTest = false;
  softwareAlarmAt = 0;
  journal(J_GARDEE, (uint8_t)idx, 0, appelant);
  Serial.printf("[SAUT] Priere %d de %02d:%02d passee sans etre jouee : re-armee\n", idx, cand.hour(), cand.minute());
  return true;
}

// GET /api/journal : du plus ancien au plus recent. Envoye par morceaux, sans
// grosse chaine en RAM interne (c'est elle qui manque a l'adhan).
void handleJournal() {
  static const char *const types[] = {"?", "demarrage", "alarme", "rien joue", "RAM insuffisante",
                                "rattrapage", "fin", "coupe", "heure non fiable",
                                "deja jouee", "desactivee", "saut evite"};
  static const char *const prieres[] = {"-", "fajr", "lever", "dhuhr", "asr", "maghrib", "isha"};
  static const char *const coupures[] = {"autre", "application", "bouton tactile", "MQTT", "diagnostic",
                                   "banc", "console serie", "mesure", "autre lecture", "decodeur"};
  static const char *const heures[] = {"inconnue", "approchee", "sure"};
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  char l[240];
  nvs_stats_t st = {};
  nvs_get_stats(NULL, &st);
  snprintf(l, sizeof(l), "{\"nvs_libres\":%u,\"nvs_total\":%u,\"evenements\":[",
           (unsigned)st.free_entries, (unsigned)st.total_entries);
  server.sendContent(l);
  Preferences j;
  bool premier = true;
  String miette = "";
  uint32_t mi = 0;
  uint8_t mr = 0;
  if (j.begin("journal", true)) {
    const uint8_t n = j.getUChar("n", 0) % JOURNAL_N;
    for (int k = 0; k < JOURNAL_N; k++) {
      char cle[6];
      snprintf(cle, sizeof(cle), "e%u", (unsigned)((n + k) % JOURNAL_N));
      EvtJournal e;
      if (j.getBytesLength(cle) != sizeof(e) || j.getBytes(cle, &e, sizeof(e)) != sizeof(e)) continue;
      char quand[20] = "inconnue";
      if (e.quand) {
        DateTime d(e.quand);
        snprintf(quand, sizeof(quand), "%04d-%02d-%02d %02d:%02d:%02d",
                 d.year(), d.month(), d.day(), d.hour(), d.minute(), d.second());
      }
      char extra[96] = "";
      if (e.type == J_DEMARRAGE) {
        snprintf(extra, sizeof(extra), ",\"cause\":\"%s\"", nomRaison((esp_reset_reason_t)e.code));
      } else if (e.type == J_ALARME) {
        snprintf(extra, sizeof(extra), ",\"synchro\":%s,\"test_sd\":%s,\"lecture\":%s",
                 (e.code & J_ACT_SYNCHRO) ? "true" : "false", (e.code & J_ACT_SDTEST) ? "true" : "false",
                 (e.code & J_ACT_LECTURE) ? "true" : "false");
      } else if (e.type == J_FIN || e.type == J_COUPE) {
        snprintf(extra, sizeof(extra), ",\"secondes\":%u,\"pct\":%u%s%s%s",
                 (unsigned)e.secondes, (unsigned)e.pct,
                 e.type == J_COUPE ? ",\"par\":\"" : "",
                 e.type == J_COUPE ? coupures[e.code < 10 ? e.code : 0] : "",
                 e.type == J_COUPE ? "\"" : "");
      } else if (e.type == J_GARDEE) {
        snprintf(extra, sizeof(extra), ",\"par\":\"%s\"", kAppelants[e.code < N_APPELANTS ? e.code : 0]);
      } else if (e.type == J_RIEN) {
        snprintf(extra, sizeof(extra), ",\"faute_de_ram\":%s", e.code ? "true" : "false");
      }
      snprintf(l, sizeof(l),
               "%s{\"quand\":\"%s\",\"evt\":\"%s\",\"priere\":\"%s\",\"piste\":%u,\"heure\":\"%s\","
               "\"dma\":%lu,\"bloc\":%lu%s}",
               premier ? "" : ",", quand, types[e.type <= J_GARDEE ? e.type : 0],
               prieres[e.priere <= 6 ? e.priere : 0], (unsigned)e.piste, heures[e.heure <= 2 ? e.heure : 0],
               (unsigned long)e.dma, (unsigned long)e.bloc, extra);
      server.sendContent(l);
      premier = false;
    }
    miette = j.getString("m", "");
    mi = j.getUInt("mi", 0);
    mr = j.getUChar("mr", 0);
    j.end();
  }
  server.sendContent("],\"reprogrammations\":[");
  bool prem = true;
  for (int a = 0; a < N_APPELANTS; a++) {
    if (!g_reprogN[a]) continue;
    DateTime d(g_reprogQuand[a]);
    snprintf(l, sizeof(l), "%s{\"par\":\"%s\",\"n\":%u,\"dernier\":\"%02d:%02d:%02d\"}",
             prem ? "" : ",", kAppelants[a], (unsigned)g_reprogN[a], d.hour(), d.minute(), d.second());
    server.sendContent(l);
    prem = false;
  }
  miette.replace("\"", "'");
  snprintf(l, sizeof(l), "],\"derniere_miette\":{\"texte\":\"%s\",\"info\":%lu,\"cause\":\"%s\"}}",
           miette.length() ? miette.c_str() : "-", (unsigned long)mi,
           miette.length() ? nomRaison((esp_reset_reason_t)mr) : "-");
  server.sendContent(l);
  server.sendContent("");
}

// [RATTRAPAGE 3.0.59] Appelee au demarrage, apres la premiere programmation :
// rejoue l'adhan que la carte etait en train de lancer quand elle a redemarre.
// Une seule reprise (le marqueur est efface d'abord) : jamais de boucle.
void rattraperAdhanInterrompu() {
  if (g_adhanEnCours != ADHAN_EN_COURS_MAGIC) return;
  g_adhanEnCours = 0;
  if (!rtcPresent || !timeUsable()) return;
  const int idx = g_adhanEnCoursIdx;
  const uint32_t maintenant = localNow().unixtime();
  if (idx < 1 || idx > 6 || maintenant < g_adhanEnCoursA || maintenant - g_adhanEnCoursA > 10UL * 60UL) return;
  int piste = 2;
  bool duaa = true;
  if (!getPrayerPlaybackForIndex(idx, piste, duaa)) return;
  prefs.begin("adhancfg", true);
  const int global = prefs.getInt("volume", 20);
  int vol = global;
  if (idx == 1) vol = prefs.getInt("ah_fajr_vol", global);
  else if (idx == 3) vol = prefs.getInt("ah_dhuhr_vol", global);
  else if (idx == 4) vol = prefs.getInt("ah_asr_vol", global);
  else if (idx == 5) vol = prefs.getInt("ah_magh_vol", global);
  else if (idx == 6) vol = prefs.getInt("ah_isha_vol", global);
  prefs.end();
  audio.volume(vol);
  if (piste == 1) piste = 2;
  Serial.printf("[RATTRAPAGE] adhan %d interrompu par un redemarrage : on le rejoue\n", idx);
  g_declencheIdx = (uint8_t)idx; g_declencheA = g_adhanEnCoursA;   // [SAUT] temoin : pas de 2e declenchement
  if (scheduledPrayerIndex == idx && scheduledPrayerTime.unixtime() == g_adhanEnCoursA) scheduleNextPrayerAlarm(11);
  journal(J_RATTRAPAGE, idx, piste);   // [JOURNAL] avant d'ouvrir le son
  shouldPlayDuaaAfterAdhan = duaa;
  g_ramAudioManque = false;
  adhanTrackBeforeDuaa = jouerAdhan(piste, idx == 1);
  if (adhanTrackBeforeDuaa) {
    journalDebutAdhan(idx, adhanTrackBeforeDuaa);
  } else {
    shouldPlayDuaaAfterAdhan = false;
    journal(J_RIEN, idx, piste, g_ramAudioManque ? 1 : 0);
  }
}

void stopPlay(const char *cause) {
  // [BRUIT BLANC] Arreter l'ocean, c'est ne plus le vouloir. Arreter l'ADHAN qui
  // l'avait interrompu, non : l'ocean revient, le bebe dort toujours.
  if (audio.estBruit()) g_bruitReprise = 0;
  audio.noterAvantStop(cause);
  shouldPlayDuaaAfterAdhan = false;
  adhanTrackBeforeDuaa = 0;
  g_lectureRituel = false;          // [RITUELS]
  if (prayerPrevLedScenario >= 0) {
    ledScenario = prayerPrevLedScenario;
    prayerPrevLedScenario = -1;
    Serial.printf("[Audio] LED restaure scenario %d apres stop\n", ledScenario);
  }
  audio.stop();
  isPlaying = false;
  demoFin = millis();               // [MOSQUEE] le repos part d'ici
  // [JOURNAL] Le son est arrete : on peut noter qui a coupe l'adhan.
  if (g_jIdx) journalFinAdhan(J_COUPE, estAdhanSuivi(g_coupure.fichier) ? codeCoupure(cause) : J_C_REMPLACE);
  prefs.begin("adhancfg", true);
  int storedVol = constrain(prefs.getInt("volume", 20), 0, 30);
  prefs.end();
  audio.volume(storedVol);
  Serial.println("[Audio] Lecture stoppee");
}

// ── [BRUIT BLANC] Lancement, reprise apres l'adhan, commande ────────────────
bool bruitLancer(const char *qui) {
  if (!g_bruitPermis) return false;
  if (audio.estBruit()) return true;
  // Un adhan (ou sa duaa) joue : il va au bout, l'ocean part derriere lui.
  if (isPlaying && prayerPrevLedScenario >= 0) { g_bruitReprise = millis() | 1; return true; }
  if (isPlaying) stopPlay("bruit blanc");
  g_bruitReprise = 0;
  if (!audio.jouerBruit(g_bruitVol)) {
    Serial.println("[BRUIT] impossible d'ouvrir le son");
    return false;
  }
  isPlaying = true;
  Serial.printf("[BRUIT] ocean lance par %s, volume %d\n", qui, g_bruitVol);
  return true;
}

// Appelee a chaque tour de loop() : l'adhan est fini, l'ocean revient.
void bruitTick() {
  static uint32_t calmeDepuis = 0;
  if (!g_bruitReprise) { calmeDepuis = 0; return; }
  if (millis() - g_bruitReprise > BRUIT_REPRISE_MAX_MS) { g_bruitReprise = 0; return; }
  if (isPlaying || audio.isRunning() || g_enchainement) { calmeDepuis = 0; return; }
  if (!calmeDepuis) { calmeDepuis = millis() | 1; return; }
  if (millis() - calmeDepuis < 2500) return;
  calmeDepuis = 0;
  bruitLancer("la fin de l'adhan");
}

// GET /api/bruit               -> etat
// GET /api/bruit?actif=1|0     -> lance | arrete
// GET /api/bruit?bascule=1     -> l'un ou l'autre
// GET /api/bruit?volume=0..30  -> son volume a lui, retenu
// Sans cle d'API, comme /api/bouton et pour la meme raison : une page web ou un
// raccourci iPhone doivent pouvoir l'appeler depuis le reseau de la maison.
void handleBruit() {
  if (!g_bruitPermis) { server.send(404, "text/plain", "Not found"); return; }
  if (server.hasArg("volume")) {
    g_bruitVol = constrain((int)server.arg("volume").toInt(), 0, 30);
    audio.volumeBruit(g_bruitVol);
    prefs.begin("adhancfg", false);
    prefs.putInt("bruit_vol", g_bruitVol);
    prefs.end();
  }
  const bool voulu = audio.estBruit() || g_bruitReprise;
  int ordre = -1;
  if (server.hasArg("actif")) ordre = server.arg("actif").toInt() != 0;
  else if (server.hasArg("bascule")) ordre = !voulu;
  bool ok = true;
  if (ordre == 1) ok = bruitLancer("la commande");
  else if (ordre == 0) {
    g_bruitReprise = 0;
    if (audio.estBruit()) stopPlay("bruit blanc");
  }
  char buf[120];
  snprintf(buf, sizeof(buf), "{\"ok\":%s,\"bruit_actif\":%d,\"apres_adhan\":%d,\"volume\":%d}",
           ok ? "true" : "false", audio.estBruit() ? 1 : 0, g_bruitReprise ? 1 : 0, g_bruitVol);
  server.send(ok ? 200 : 500, "application/json", buf);
}

// Appelee depuis loop() quand la lecture I2S se termine naturellement
// [CORAN] La sourate suivante, s'il y en a une.
// Les recitations sont rangees en /quran/<recitateur>/001.mp3 a 114.mp3 : on
// calcule le numero suivant au lieu de lister le dossier, ce qui couterait une
// centaine d'entrees a lire sur une SD a 1 MHz, en plein enchainement.
// Ne concerne QUE ce classement : /quran/al-kahf.mp3 et les adhans de /mp3/
// n'ont pas de suite, et l'adhan a deja son propre enchainement vers la duaa.
static bool coranSuivante(const char *fini, char *suivant, size_t n) {
  if (!fini || strncmp(fini, "/quran/", 7) != 0) return false;
  const char *barre = strrchr(fini, '/');
  if (!barre || barre == fini + 6) return false;          // pas de sous-dossier
  const char *nom = barre + 1;
  if (strlen(nom) != 7 || strcasecmp(nom + 3, ".mp3") != 0) return false;
  if (!isdigit((unsigned char)nom[0]) || !isdigit((unsigned char)nom[1])
      || !isdigit((unsigned char)nom[2])) return false;
  const int num = (nom[0] - '0') * 100 + (nom[1] - '0') * 10 + (nom[2] - '0');
  if (num < 1 || num >= 114) return false;                // 114 = derniere sourate
  snprintf(suivant, n, "%.*s%03d.mp3", (int)(barre - fini + 1), fini, num + 1);
  return SD.exists(suivant);
}

// [FLUX 3.0.62] La meme chose pour un recitateur ecoute par Internet :
// https://…/<prefixe>NNN.mp3 -> NNN+1, jusqu'a 114. L'application enchainait
// seule et seulement si elle voyait la fin : rien ne suivait telephone verrouille
// (iOS l'endort), ni meme appli ouverte le 01/11/2026 sur la box neuve d'Adel.
// Trois chiffres exactement (mp3quran « 085.mp3 », IslamHouse « fr-085.mp3 ») :
// les adhans en ont quatre (« 0005.mp3 ») et ne doivent pas s'enchainer.
static bool fluxSuivant(const char *url, char *suivant, size_t n) {
  if (!url || strncmp(url, "https://", 8) != 0) return false;
  const char *barre = strrchr(url, '/');
  if (!barre) return false;
  const char *nom = barre + 1;
  const size_t l = strlen(nom);
  if (l < 7 || strcasecmp(nom + l - 4, ".mp3") != 0) return false;
  const char *c = nom + l - 7;
  if (!isdigit((unsigned char)c[0]) || !isdigit((unsigned char)c[1])
      || !isdigit((unsigned char)c[2])) return false;
  if (c > nom && isdigit((unsigned char)c[-1])) return false;   // quatre chiffres : un adhan
  const int num = (c[0] - '0') * 100 + (c[1] - '0') * 10 + (c[2] - '0');
  if (num < 1 || num >= 114) return false;
  const int debut = (int)(c - url);
  if ((size_t)debut + 8 > n) return false;
  snprintf(suivant, n, "%.*s%03d.mp3", debut, url, num + 1);
  return true;
}

void onPlaybackFinished() {
  // [JOURNAL] L'adhan suivi vient de finir : au bout, lache par le decodeur, ou
  // remplace plus tot par une autre lecture. Le son est arrete : on peut ecrire.
  if (g_jIdx) {
    if (!estAdhanSuivi(g_coupure.fichier)) journalFinAdhan(J_COUPE, J_C_REMPLACE);
    else if (strcmp(g_coupure.cause, "fin du fichier") == 0) journalFinAdhan(J_FIN, 0);
    else journalFinAdhan(J_COUPE, J_C_DECODEUR);
  }
  // [CORAN] Enchainer la sourate suivante. On exige que la lecture se soit
  // terminee NATURELLEMENT : g_coupure porte la cause, et « decodeur : la carte
  // SD ne repond plus » ne doit pas faire sauter a la suivante en masquant le
  // probleme. Un arret par le bouton ou l'application ne passe pas ici du tout,
  // stopPlay() ayant deja mis isPlaying a false.
  // [RITUELS] Sauf a la fin d'un rituel : il joue son contenu, rien de plus. Un
  // rituel du vendredi sur /quran/<recitateur>/018.mp3 ne doit pas derouler
  // tout le reste du Coran. On le reconnait au fichier qui vient de finir, pour
  // qu'une sourate lancee a la main par-dessus garde son enchainement.
  // [FLUX 3.0.62] Un flux se reconnait a son numero de lancement, pas au fichier.
  const bool finFlux = strcmp(g_coupure.cause, "fin du flux") == 0;
  const bool finRituel = g_lectureRituel
      && (finFlux ? (g_rituelGenFlux && g_rituelGenFlux == audio.genFlux())
                  : (strcmp(g_coupure.fichier, g_rituelFichiers[0]) == 0
                     || strcmp(g_coupure.fichier, g_rituelFichiers[1]) == 0));
  g_lectureRituel = false;
  char suivante[40];
  char urlSuivante[301];
  if (!finRituel && !shouldPlayDuaaAfterAdhan
      && strcmp(g_coupure.cause, "fin du fichier") == 0
      && coranSuivante(g_coupure.fichier, suivante, sizeof(suivante))) {
    Serial.printf("[Coran] %s termine, enchaine sur %s\n", g_coupure.fichier, suivante);
    g_enchainement = true;          // la box reste « en lecture » pour l'application
    delay(300);
    const bool ok = audio.playPath(suivante);
    g_enchainement = false;
    if (ok) { isPlaying = true; return; }
    Serial.println("[Coran] enchainement refuse, on s'arrete la");
  } else if (!finRituel && !shouldPlayDuaaAfterAdhan && finFlux
             && fluxSuivant(audio.urlFlux(), urlSuivante, sizeof(urlSuivante))) {
    // Copie du repli AVANT playUrl, qui vide celui du flux fini. Le repli suit
    // la meme numerotation sur la carte (/quran/<recitateur>/NNN.mp3).
    char repli[65] = {0};
    if (audio.repliFlux()[0] && !coranSuivante(audio.repliFlux(), repli, sizeof(repli))) repli[0] = 0;
    Serial.printf("[Coran] flux termine, enchaine sur %s\n", urlSuivante);
    g_enchainement = true;
    int r = 0;
    // Deux essais : l'ouverture TLS juste apres la fermeture de la precedente
    // peut echouer une fois. Chaque essai peut bloquer loop() ~10 s.
    for (int essai = 0; essai < 2 && !r; essai++) {
      if (_wdtArmed) esp_task_wdt_reset();
      delay(essai ? 1500 : 300);
      r = audio.playUrl(urlSuivante, repli[0] ? repli : nullptr);
    }
    g_enchainement = false;
    if (r) { isPlaying = true; return; }
    Serial.println("[Coran] flux suivant injoignable, on s'arrete la");
  }
  isPlaying = false;
  demoFin = millis();               // [MOSQUEE] le repos part d'ici
  if (shouldPlayDuaaAfterAdhan && adhanTrackBeforeDuaa > 0) {
    int adhanTrack = adhanTrackBeforeDuaa;
    shouldPlayDuaaAfterAdhan = false;
    adhanTrackBeforeDuaa = 0;
    Serial.printf("[Audio] Adhan (track %d) termine, lecture duaa (track 1)\n", adhanTrack);
    delay(500);
    playTrack(1);
  } else {
    if (prayerPrevLedScenario >= 0) {
      ledScenario = prayerPrevLedScenario;
      prayerPrevLedScenario = -1;
      Serial.printf("[Audio] LED restaure scenario %d apres lecture\n", ledScenario);
    }
    prefs.begin("adhancfg", true);
    int storedVol = constrain(prefs.getInt("volume", 20), 0, 30);
    prefs.end();
    audio.volume(storedVol);
    Serial.println("[Audio] Lecture terminee");
  }
}

// ── MQTT callback ─────────────────────────────────────────────────────────────
// [MOSQUEE] Un ordre venu du telephone d'un fidele est-il acceptable ?
// Renvoie true si on peut jouer. Remplit demoRefus sinon, pour que la page
// puisse dire pourquoi plutot que de rester muette.
static bool demoAutorise() {
  if (!demoActif) return true;                       // boite de client : rien ne change
  demoRefus = "";

  // Silence autour des heures de priere : DESACTIVE par defaut depuis la 3.0.35,
  // sur demande d'Adel. Les deux reglages restent (avant_priere_min et
  // apres_priere_min, a 0) : si un imam demande ce silence, un appel a
  // /api/mosquee le rallume sans reflasher le boitier sur place.
  if ((demoAvantPriere || demoApresPriere) && rtcPresent && timeUsable()) {
    DateTime maintenant = localNow();
    DateTime prochaine; int idx = 0;
    if (demoAvantPriere && computeNextPrayer(maintenant, prochaine, idx)) {
      const long avant = (long)(prochaine.unixtime() - maintenant.unixtime());
      if (avant >= 0 && avant <= (long)demoAvantPriere * 60L) {
        demoRefus = "la priere approche"; return false;
      }
    }
    if (demoApresPriere && demoPriereA > 0) {
      const long depuis = (long)(maintenant.unixtime() - (uint32_t)demoPriereA);
      if (depuis >= 0 && depuis <= (long)demoApresPriere * 60L) {
        demoRefus = "priere en cours"; return false;
      }
    }
  }

  // On peut couper et relancer quand on veut, meme en plein adhan : c'est une
  // demonstration, le visiteur doit pouvoir essayer tout de suite. playPath()
  // arrete de lui-meme la lecture en cours avant d'en ouvrir une autre.
  // delai_s reste reglable si un jour un groupe en abuse ; a 0 il ne fait rien.
  if (demoDelaiS > 0 && demoFin && millis() - demoFin < demoDelaiS * 1000UL) {
    const unsigned long reste = (demoDelaiS * 1000UL - (millis() - demoFin)) / 1000UL + 1;
    demoRefus = "patientez " + String(reste) + " s"; return false;
  }
  return true;
}

// [MOSQUEE] Plafonne le volume avant toute lecture declenchee a distance.
static void demoBriderVolume() {
  if (!demoActif) return;
  prefs.begin("adhancfg", true);
  const int vol = constrain(prefs.getInt("volume", 20), 0, 30);
  prefs.end();
  if (vol > demoVolumeMax) audio.volume(demoVolumeMax);
}

void mqttCallback(char *topic, byte *payload, unsigned int len) {
  char msg[len + 1];
  memcpy(msg, payload, len);
  msg[len] = '\0';
  Serial.printf("[MQTT] %s → %s\n", topic, msg);

  // [MOSQUEE] Les sujets recus sont prefixes : on compare sur le suffixe.
  const String sujet(topic);
  auto est = [&](const char *t) { return sujet.endsWith(String(t + 8)); };

  if (est(TOPIC_ADHAN_TRIGGER)) {
    if (!demoAutorise()) {
      Serial.printf("[MOSQUEE] adhan refuse : %s\n", demoRefus.c_str());
      mqtt.publish(topicPour(TOPIC_AUDIO_STATUS).c_str(), ("refus:" + demoRefus).c_str());
      return;
    }
    demoBriderVolume();
    int track = (len > 0) ? atoi(msg) : 2;
    if (track < 2) track = 2;  // jamais track 1 (duaa) comme adhan
    shouldPlayDuaaAfterAdhan = true;
    adhanTrackBeforeDuaa = track;
    // Activate prayer LED scene
    if (prayerPrevLedScenario < 0) {
      prayerPrevLedScenario = ledScenario;
      ledScenario = SCENE_PRAYER;
      Serial.printf("MQTT adhan: LED switched to PRAYER scene (was %d)\n", prayerPrevLedScenario);
    }
    adhanTrackBeforeDuaa = jouerAdhan(track, false);
    if (adhanTrackBeforeDuaa) {
      mqtt.publish(topicPour(TOPIC_AUDIO_STATUS).c_str(), "playing");
    } else {
      mqtt.publish(topicPour(TOPIC_AUDIO_STATUS).c_str(), "refus:fichier absent");
    }

  } else if (est(TOPIC_AUDIO_PLAY)) {
    // Le message est soit un NUMERO de piste - /mp3/000N.mp3, les adhans et la
    // duaa - soit un CHEMIN complet. Le Coran et les azkar ne sont pas
    // numerotes : ils vivent dans /quran/ et /azkar/. Sans ce second cas, la
    // page en mosquee ne pouvait lancer ni sourate ni azkar, et le firmware
    // cherchait un /mp3/0007.mp3 qui n'existe sur aucune carte.
    if (msg[0] == '/') {
      if (!demoAutorise()) {
        Serial.printf("[MOSQUEE] lecture refusee : %s\n", demoRefus.c_str());
        mqtt.publish(topicPour(TOPIC_AUDIO_STATUS).c_str(), ("refus:" + demoRefus).c_str());
        return;
      }
      demoBriderVolume();
      shouldPlayDuaaAfterAdhan = false;   // pas de duaa derriere une sourate
      adhanTrackBeforeDuaa = 0;
      if (audio.playPath(msg)) {
        isPlaying = true;
        mqtt.publish(topicPour(TOPIC_AUDIO_STATUS).c_str(), "playing");
      } else {
        Serial.printf("[MOSQUEE] fichier absent : %s\n", msg);
        mqtt.publish(topicPour(TOPIC_AUDIO_STATUS).c_str(), "refus:fichier absent");
      }
      return;
    }
    int track = atoi(msg);
    if (track > 0) {
      if (!demoAutorise()) {
        Serial.printf("[MOSQUEE] lecture refusee : %s\n", demoRefus.c_str());
        mqtt.publish(topicPour(TOPIC_AUDIO_STATUS).c_str(), ("refus:" + demoRefus).c_str());
        return;
      }
      demoBriderVolume();
      // Si un adhan etait en cours, sa duaa ne doit pas s'enchainer derriere la
      // piste qu'on vient de demander a la place.
      shouldPlayDuaaAfterAdhan = false;
      adhanTrackBeforeDuaa = 0;
      if (playTrack(track)) {
        mqtt.publish(topicPour(TOPIC_AUDIO_STATUS).c_str(), "playing");
      } else {
        mqtt.publish(topicPour(TOPIC_AUDIO_STATUS).c_str(), "refus:fichier absent");
      }
    }

  } else if (est(TOPIC_AUDIO_STOP)) {
    stopPlay("MQTT");
    mqtt.publish(topicPour(TOPIC_AUDIO_STATUS).c_str(), "stopped");

  } else if (est(TOPIC_AUDIO_VOLUME)) {
    // En mode demonstration le plafond s'applique AUSSI au reglage direct.
    int vol = constrain(atoi(msg), 0, demoActif ? demoVolumeMax : 30);
    audio.volume(vol);
    prefs.begin("adhancfg", false);
    prefs.putInt("volume", vol);
    prefs.end();
    mqttPublishStatus();   // la page se recale tout de suite, pas dans 30 s

  } else if (est(TOPIC_LED_SCENARIO)) {
    int sc = atoi(msg);
    if (sc >= 0 && sc < TOTAL_SCENES) {
      ledScenario = sc;
      prefs.begin("adhancfg", false);
      prefs.putInt("led_scenario", sc);
      prefs.end();
    }

  } else if (est(TOPIC_LED_BRIGHTNESS)) {
    int br = constrain(atoi(msg), 0, 100);
    ledBrightness = br;
    prefs.begin("adhancfg", false);
    prefs.putInt("brightness", br);
    prefs.end();
  }
}

// ── MQTT reconnect ─────────────────────────────────────────────────────────────
void reconnectMQTT() {
  static unsigned long lastAttempt = 0;
  if (millis() - lastAttempt < MQTT_RECONNECT_MS) return;
  lastAttempt = millis();

  prefs.begin("adhancfg", true);
  String broker = prefs.getString("mqtt_broker", "");
  prefs.end();
  if (broker.length() == 0) return;  // broker pas encore configuré

  mqtt.setServer(broker.c_str(), MQTT_PORT);
  mqtt.setCallback(mqttCallback);
  // Par defaut PubSubClient attend 15 s un octet manquant au milieu d'un paquet.
  // Pendant une lecture, 15 s d'arret c'est l'audio coupe net. Une seconde
  // suffit largement sur un reseau local, et ne se produit qu'en cas de paquet
  // TCP tronque.
  mqtt.setSocketTimeout(1);
  // Et par defaut le broker nous lache si loop() n'a pas tourne depuis 15 s.
  // Une minute laisse passer un adhan entier meme si la boucle est chargee.
  mqtt.setKeepAlive(60);

  Serial.printf("[MQTT] Connecting to %s…\n", broker.c_str());
  const String clientId = String(MQTT_CLIENT_ID_BASE) + "-" + deviceIdMqtt();
  const String sujetPresence = topicPour(TOPIC_PRESENCE);
  // Testament : retenu, pour que la page le trouve des son abonnement.
  if (mqtt.connect(clientId.c_str(), nullptr, nullptr,
                   sujetPresence.c_str(), 0, true, "absente")) {
    Serial.println("[MQTT] Connected");
    mqtt.publish(sujetPresence.c_str(), "presente", /*retain=*/true);
    mqtt.subscribe(topicPour(TOPIC_ADHAN_TRIGGER).c_str());
    mqtt.subscribe(topicPour(TOPIC_AUDIO_PLAY).c_str());
    mqtt.subscribe(topicPour(TOPIC_AUDIO_STOP).c_str());
    mqtt.subscribe(topicPour(TOPIC_AUDIO_VOLUME).c_str());
    mqtt.subscribe(topicPour(TOPIC_LED_SCENARIO).c_str());
    mqtt.subscribe(topicPour(TOPIC_LED_BRIGHTNESS).c_str());
    mqttPublishStatus();
  } else {
    Serial.printf("[MQTT] Failed rc=%d — retry in %lus\n", mqtt.state(), MQTT_RECONNECT_MS / 1000);
  }
}

// ── MQTT publish helpers ────────────────────────────────────────────────────────
void mqttPublishStatus() {
  if (!mqtt.connected()) return;
  // [MOSQUEE] volume et plafond en font partie : la page de demonstration lit ce
  // message retenu pour dessiner son curseur a la bonne echelle, au lieu de
  // coder le plafond en dur et de se desynchroniser des qu'on le change.
  prefs.begin("adhancfg", true);
  const int volCourant = constrain(prefs.getInt("volume", 20), 0, 30);
  prefs.end();
  char buf[192];
  snprintf(buf, sizeof(buf),
           "{\"ip\":\"%s\",\"rssi\":%d,\"playing\":%s,\"led\":%d,\"brightness\":%d,"
           "\"volume\":%d,\"volume_max\":%d}",
           WiFi.localIP().toString().c_str(),
           WiFi.RSSI(),
           isPlaying ? "true" : "false",
           ledScenario,
           ledBrightness,
           volCourant,
           demoActif ? demoVolumeMax : 30);
  mqtt.publish(topicPour(TOPIC_STATUS).c_str(), buf, /*retain=*/true);
}

void mqttPublishPrayerFired(int prayerIndex) {
  if (!mqtt.connected()) return;
  char buf[32];
  snprintf(buf, sizeof(buf), "{\"prayer\":%d}", prayerIndex);
  mqtt.publish(topicPour(TOPIC_PRAYER_FIRED).c_str(), buf);
}

// ── HTTP handler : config broker MQTT ─────────────────────────────────────────
void handleMqttConfig() {
  if (server.method() == HTTP_POST) {
    if (!requireApiKey()) return;
    String body = getRequestBody();
    String broker = parseJsonString(body, "broker");
    if (broker.length() == 0) {
      broker = server.arg("broker");
    }
    broker.trim();
    prefs.begin("adhancfg", false);
    prefs.putString("mqtt_broker", broker);
    prefs.end();
    mqtt.setServer(broker.c_str(), MQTT_PORT);
    mqtt.setCallback(mqttCallback);
    server.send(200, "application/json", "{\"ok\":true}");
  } else {
    prefs.begin("adhancfg", true);
    String broker = prefs.getString("mqtt_broker", "");
    prefs.end();
    String json = "{\"broker\":\"" + broker + "\",\"connected\":" + (mqtt.connected() ? "true" : "false") + "}";
    server.send(200, "application/json", json);
  }
}


// ============ AdhanBox V2 : Azkar / Coran + sync de contenu ============
#include <HTTPClient.h>

// Pile de la tache loop() agrandie (decodage MP3 = gourmand en pile)
SET_LOOP_TASK_STACK_SIZE(16384);

// ── [RITUELS] Automatisations generalisees ──────────────────────────────────
// Jusqu'a la 3.0.48, quatre automatisations figees (azkar du matin et du soir,
// Al-Kahf, Al-Mulk), a heure fixe. Un rituel generalise l'idee : jusqu'a 12,
// un titre libre, un contenu SD ou HTTPS, une heure fixe OU relative a une
// priere (« 15 min apres Fajr »), qui suit alors les horaires toute l'annee.
// Stockage : espace NVS « rituels », cle « liste », un rituel par ligne, dans
// le format meme du POST /api/rituels :
//   id|en|titre|mode|h|m|priere|decalage|jours|vol|contenu|repli
#define RITUELS_MAX            12
#define RITUEL_ID_MAX          12
#define RITUEL_TITRE_MAX       40    // octets UTF-8, pas caracteres
#define RITUEL_CHEMIN_MAX      64    // chemin SD : contenu ou repli
#define RITUEL_URL_MAX         300   // comme /api/audio/stream

struct Rituel {
  char    id[RITUEL_ID_MAX + 1];
  char    titre[RITUEL_TITRE_MAX + 1];
  char    contenu[RITUEL_URL_MAX + 1];    // « /... » sur la SD, ou « https://... »
  char    repli[RITUEL_CHEMIN_MAX + 1];   // copie SD si le flux ne vient pas
  uint8_t en, mode, h, m, priere, jours, vol;   // priere : 0 Fajr, 1 lever, 2 Dhuhr..5 Isha
  int16_t decalage;                       // minutes apres (ou avant) la priere
  int32_t faitJour;                       // AAAAMMJJ du dernier declenchement, en RAM
};

// 12 x ~440 octets : en PSRAM quand elle existe. La RAM interne decide de la
// taille du coussin DMA de l'audio (voir dimensionnerCoussin) ; des reglages
// n'ont rien a y faire.
static Rituel *g_rituels = nullptr;
static int     g_nbRituels = 0;

// « Deja joue aujourd'hui » double en memoire RTC_NOINIT, comme la miette de
// [PLANTAGE] : elle survit a un redemarrage logiciel (mise a jour, plantage,
// chien de garde), pas a une coupure de courant. Sans elle, une mise a jour
// faite a 7 h 10 rejouerait les azkar de 7 h (fenetre de rattrapage), et un
// flux qui ferait tomber la carte la referait tomber en boucle pendant 30 min.
// Magique + somme : au premier allumage, cette memoire contient n'importe quoi.
#define FAITS_MAGIC 0x52495455u      // « RITU »
struct FaitsRtc {
  uint32_t magic, somme;
  char     id[RITUELS_MAX][RITUEL_ID_MAX + 1];
  int32_t  jour[RITUELS_MAX];
};
RTC_NOINIT_ATTR FaitsRtc g_faitsRtc;

static uint32_t faitsSomme() {                  // FNV-1a sur ids et jours
  uint32_t h = 2166136261u;
  const uint8_t *p = (const uint8_t *)g_faitsRtc.id;
  for (size_t i = 0; i < sizeof(g_faitsRtc.id); i++) { h ^= p[i]; h *= 16777619u; }
  p = (const uint8_t *)g_faitsRtc.jour;
  for (size_t i = 0; i < sizeof(g_faitsRtc.jour); i++) { h ^= p[i]; h *= 16777619u; }
  return h;
}
// Recopie les drapeaux de la liste en memoire RTC, apres chaque changement.
static void faitsSauver() {
  memset(g_faitsRtc.id, 0, sizeof(g_faitsRtc.id));
  memset(g_faitsRtc.jour, 0, sizeof(g_faitsRtc.jour));
  for (int i = 0; i < g_nbRituels; i++) {
    strcpy(g_faitsRtc.id[i], g_rituels[i].id);
    g_faitsRtc.jour[i] = g_rituels[i].faitJour;
  }
  g_faitsRtc.somme = faitsSomme();
  g_faitsRtc.magic = FAITS_MAGIC;
}
// Au demarrage : reprend les drapeaux d'avant le redemarrage, s'ils sont sains.
static void faitsRelire() {
  if (g_faitsRtc.magic != FAITS_MAGIC || g_faitsRtc.somme != faitsSomme()) return;
  for (int i = 0; i < g_nbRituels; i++)
    for (int k = 0; k < RITUELS_MAX; k++)
      if (strcmp(g_faitsRtc.id[k], g_rituels[i].id) == 0) { g_rituels[i].faitJour = g_faitsRtc.jour[k]; break; }
}

static Rituel *rituelsAllouer() {
  const size_t n = RITUELS_MAX * sizeof(Rituel);
  Rituel *t = (Rituel *)heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!t) t = (Rituel *)calloc(1, n);            // sans PSRAM : RAM interne
  return t;
}

static Rituel *rituelParId(Rituel *t, int n, const char *id) {
  for (int i = 0; t && i < n; i++) if (strcmp(t[i].id, id) == 0) return &t[i];
  return nullptr;
}

static bool dateValide(const DateTime &d) {
  return d.year() >= 2020 && d.year() <= 2100 && d.month() >= 1 && d.month() <= 12
      && d.day() >= 1 && d.day() <= 31;
}
static int32_t cleJour(const DateTime &d) {
  return (int32_t)d.year() * 10000L + d.month() * 100 + d.day();
}

// Entier strict : signe facultatif puis 1 a 4 chiffres, rien d'autre. atoi()
// seul prendrait « 7h » pour 7 et une chaine vide pour 0 : un rituel partirait
// a minuit sans que personne ne comprenne pourquoi.
static bool rituelEntier(const char *s, int mini, int maxi, int &out) {
  const char *p = (*s == '-' || *s == '+') ? s + 1 : s;
  const size_t n = strlen(p);
  if (n < 1 || n > 4) return false;
  for (size_t i = 0; i < n; i++) if (p[i] < '0' || p[i] > '9') return false;
  const int v = (*s == '-') ? -atoi(p) : atoi(p);
  if (v < mini || v > maxi) return false;
  out = v;
  return true;
}

// UTF-8 strict (RFC 3629). L'application decode la reponse JSON avec un
// decodeur qui refuse l'UTF-8 mal forme : un seul titre abime rendrait TOUTE
// la liste illisible, pas seulement ce rituel.
static bool utf8Valide(const char *s) {
  const uint8_t *p = (const uint8_t *)s;
  while (*p) {
    const uint8_t c = *p++;
    if (c < 0x80) continue;
    int suite;
    uint8_t bas = 0x80, haut = 0xBF;              // bornes du 2e octet
    if (c >= 0xC2 && c <= 0xDF) suite = 1;
    else if (c >= 0xE0 && c <= 0xEF) { suite = 2; if (c == 0xE0) bas = 0xA0; if (c == 0xED) haut = 0x9F; }
    else if (c >= 0xF0 && c <= 0xF4) { suite = 3; if (c == 0xF0) bas = 0x90; if (c == 0xF4) haut = 0x8F; }
    else return false;
    for (int k = 0; k < suite; k++, p++) {
      if (*p < bas || *p > haut) return false;    // la fin de chaine (0) aussi
      bas = 0x80; haut = 0xBF;
    }
  }
  return true;
}

// Chemin sur la SD : « / » en tete, 64 octets au plus, UTF-8 valide, aucun
// caractere de controle. `audio` : .mp3 ou .wav, comme playPath() qui choisit
// son decodeur sur l'extension.
static bool rituelCheminSD(const char *s, bool audio) {
  const size_t n = strlen(s);
  if (n < 2 || n > RITUEL_CHEMIN_MAX || s[0] != '/') return false;
  for (const char *p = s; *p; p++) if ((uint8_t)*p < 0x20 || *p == 0x7F) return false;
  if (!utf8Valide(s)) return false;
  if (audio && (n < 5 || (strcasecmp(s + n - 4, ".mp3") != 0 && strcasecmp(s + n - 4, ".wav") != 0)))
    return false;
  return true;
}

// URL HTTPS, 300 octets au plus comme /api/audio/stream. ASCII imprimable sans
// espace : une URL voyage encodee, et un retour a la ligne glisse dedans
// finirait dans la requete HTTP. Jamais de http:// : un flux en clair se
// laisse remplacer en route.
static bool rituelUrl(const char *s) {
  const size_t n = strlen(s);
  if (n <= 8 || n > RITUEL_URL_MAX || strncmp(s, "https://", 8) != 0) return false;
  for (const char *p = s; *p; p++) if ((uint8_t)*p <= 0x20 || (uint8_t)*p >= 0x7F) return false;
  return true;
}

// Valide les 12 champs d'une ligne et remplit r. Rend nullptr si tout va bien,
// sinon la raison, telle que l'application l'affichera.
static const char *rituelChamps(char *const f[12], Rituel &r) {
  memset(&r, 0, sizeof(r));
  static const char ID_INVALIDE[] = "id invalide (1 a 12 caracteres parmi a-z 0-9 _ -)";
  const size_t li = strlen(f[0]);
  if (li < 1 || li > RITUEL_ID_MAX) return ID_INVALIDE;
  for (const char *q = f[0]; *q; q++)
    if (!((*q >= 'a' && *q <= 'z') || (*q >= '0' && *q <= '9') || *q == '_' || *q == '-')) return ID_INVALIDE;
  memcpy(r.id, f[0], li + 1);
  int v;
  if (!rituelEntier(f[1], 0, 1, v)) return "en invalide (0 ou 1)";
  r.en = v;
  const size_t lt = strlen(f[2]);
  if (lt > RITUEL_TITRE_MAX) return "titre trop long (40 octets max)";
  if (!utf8Valide(f[2])) return "titre invalide (UTF-8 mal forme)";
  memcpy(r.titre, f[2], lt + 1);
  if (!rituelEntier(f[3], 0, 1, v)) return "mode invalide (0 heure fixe, 1 priere)";
  r.mode = v;
  if (!rituelEntier(f[4], 0, 23, v)) return "h invalide (0 a 23)";
  r.h = v;
  if (!rituelEntier(f[5], 0, 59, v)) return "m invalide (0 a 59)";
  r.m = v;
  if (!rituelEntier(f[6], 0, 5, v)) return "priere invalide (0 a 5)";
  r.priere = v;
  if (!rituelEntier(f[7], -180, 240, v)) return "decalage invalide (-180 a 240)";
  r.decalage = v;
  if (!rituelEntier(f[8], 0, 127, v)) return "jours invalide (0 a 127)";
  r.jours = v;
  if (!rituelEntier(f[9], 0, 30, v)) return "vol invalide (0 a 30)";
  r.vol = v;
  if (!rituelCheminSD(f[10], true) && !rituelUrl(f[10]))
    return "contenu invalide (chemin SD .mp3 ou .wav de 64 octets max, ou URL https de 300 octets max)";
  strcpy(r.contenu, f[10]);
  if (f[11][0] && !rituelCheminSD(f[11], false)) return "repli invalide (vide ou chemin SD de 64 octets max)";
  strcpy(r.repli, f[11]);
  return nullptr;
}

// Une ligne, decoupee EN PLACE (les « | » deviennent des fins de chaine).
// strict (POST) : exactement 12 champs. Sinon (NVS) les champs en trop sont
// ignores : une liste ecrite par une version plus recente, qui en aurait
// ajoute en fin de ligne, se relit encore apres un retour en arriere.
static bool rituelLire(char *ligne, Rituel &r, bool strict, String &raison) {
  int nb = 1;
  for (const char *q = ligne; *q; q++) if (*q == '|') nb++;
  if (nb < 12 || (strict && nb > 12)) {
    raison = "12 champs separes par | attendus, " + String(nb) + " recus";
    return false;
  }
  char *f[12];
  char *p = ligne;
  for (int i = 0; i < 12; i++) {
    f[i] = p;
    char *barre = strchr(p, '|');
    if (!barre) break;                            // dernier champ
    *barre = 0;
    p = barre + 1;
  }
  const char *err = rituelChamps(f, r);
  if (err) { raison = err; return false; }
  return true;
}

// Analyse un texte complet (corps du POST ou blob NVS), modifie en place. Les
// lignes vides ne comptent pas (corps termine par un saut de ligne, liste vide
// enregistree « \n ») mais sont numerotees, pour que « ligne N » designe la
// bonne. strict (POST) : s'arrete a la premiere erreur et la rend, sous la
// forme « ligne N : raison ». Sinon (NVS) : saute la ligne fautive et continue,
// une ligne abimee ne doit pas faire perdre les autres.
static String rituelsAnalyser(char *texte, Rituel *dest, int &n, bool strict) {
  n = 0;
  int numero = 0;
  char *p = texte;
  while (*p) {
    numero++;
    char *fin = strchr(p, '\n');
    if (fin) *fin = 0;
    size_t l = strlen(p);
    if (l && p[l - 1] == '\r') p[--l] = 0;        // fins de ligne CRLF
    if (l) {
      String raison;
      bool ok;
      if (n >= RITUELS_MAX) { ok = false; raison = "trop de rituels (12 max)"; }
      else ok = rituelLire(p, dest[n], strict, raison);
      if (ok && rituelParId(dest, n, dest[n].id)) { ok = false; raison = "id en double"; }
      if (ok) n++;
      else {
        String e = "ligne " + String(numero) + " : " + raison;
        if (strict) return e;
        Serial.printf("[RITUELS] NVS, %s -> ignoree\n", e.c_str());
      }
    }
    if (!fin) break;
    p = fin + 1;
  }
  return "";
}

static void rituelLigne(String &s, const Rituel &r) {
  char nums[40];
  snprintf(nums, sizeof(nums), "|%d|%d|%d|%d|%d|%d|%d|",
           r.mode, r.h, r.m, r.priere, r.decalage, r.jours, r.vol);
  s += r.id; s += '|'; s += (r.en ? '1' : '0'); s += '|'; s += r.titre;
  s += nums; s += r.contenu; s += '|'; s += r.repli; s += '\n';
}

// Un blob et non une chaine : nvs_set_str plafonne a 4000 octets, et 12
// rituels avec URL en font jusqu'a 5,3 Ko. Rend faux si la NVS refuse (pleine) :
// l'appelant garde alors l'ancienne liste, en RAM comme en NVS.
static bool rituelsEnregistrer(const Rituel *t, int n) {
  String s;
  s.reserve(n * 160 + 2);
  for (int i = 0; i < n; i++) rituelLigne(s, t[i]);
  // Preferences refuse un blob vide : une liste vide s'ecrit « \n ». Il faut
  // qu'elle EXISTE quand meme, sinon le demarrage suivant croirait a une
  // premiere fois et ressusciterait les quatre anciennes automatisations.
  if (!n) s = "\n";
  prefs.begin("rituels", false);
  const size_t ecrit = prefs.putBytes("liste", s.c_str(), s.length());
  const size_t libres = prefs.freeEntries();
  prefs.end();
  if (ecrit != s.length()) {
    Serial.printf("[RITUELS] NVS : enregistrement refuse (%u octets, %u entrees libres)\n",
                  (unsigned)s.length(), (unsigned)libres);
    return false;
  }
  return true;
}

// Les quatre automatisations de la 3.0.48 : identifiant (qui devient celui du
// rituel), prefixe de leurs cles dans v2cfg, titre et contenu d'origine,
// reglages par defaut, et priere + decalage proposes si l'usager passe en
// mode « priere ». Sert a la migration et a /api/azkarcoran.
struct RituelAncien { const char *id, *pfx, *titre, *contenu; uint8_t h, jours, priere; int16_t decalage; };
static const RituelAncien RITUELS_ANCIENS[4] = {
  { "sabah", "sa", "Azkar du matin",  "/azkar/sabah.mp3",    7, 0x7F, 0, 15 },
  { "masaa", "ma", "Azkar du soir",   "/azkar/masaa.mp3",   18, 0x7F, 3, 15 },
  { "kahf",  "ka", "Sourate Al-Kahf", "/quran/al-kahf.mp3",  9, 0x20, 2, 30 },  // 0x20 = vendredi
  { "mulk",  "mu", "Sourate Al-Mulk", "/quran/al-mulk.mp3", 22, 0x7F, 5, 30 },
};

// Premier demarrage en 3.0.49 : les quatre automatisations de la 3.0.48
// (espace « v2cfg ») deviennent quatre rituels, avec LEURS reglages et a heure
// fixe comme avant. L'espace v2cfg n'est pas efface : un retour en 3.0.48
// retrouve ses reglages.
static int rituelsMigrer(Rituel *t) {
  prefs.begin("v2cfg", true);     // absent (carte neuve) : les get* rendent les defauts
  for (int i = 0; i < 4; i++) {
    const RituelAncien &a = RITUELS_ANCIENS[i];
    Rituel &r = t[i];
    memset(&r, 0, sizeof(r));
    strcpy(r.id, a.id);
    strcpy(r.titre, a.titre);
    strcpy(r.contenu, a.contenu);
    char k[8];
    // La 3.0.48 ne validait rien : on ramene dans les bornes. Les jours sont
    // masques et non bornes, elle ne lisait deja que les bits 0 a 6.
    snprintf(k, sizeof(k), "%sEn", a.pfx); r.en    = prefs.getBool(k, false) ? 1 : 0;
    snprintf(k, sizeof(k), "%sH",  a.pfx); r.h     = constrain(prefs.getInt(k, a.h), 0, 23);
    snprintf(k, sizeof(k), "%sM",  a.pfx); r.m     = constrain(prefs.getInt(k, 0), 0, 59);
    snprintf(k, sizeof(k), "%sV",  a.pfx); r.vol   = constrain(prefs.getInt(k, 20), 0, 30);
    snprintf(k, sizeof(k), "%sD",  a.pfx); r.jours = prefs.getInt(k, a.jours) & 0x7F;
    r.mode = 0;
    r.priere = a.priere;
    r.decalage = a.decalage;
  }
  prefs.end();
  return 4;
}

// Charge la liste au premier appel (loop(), ou une requete HTTP si elle passe
// avant). Pas de liste en NVS = premier demarrage en 3.0.49 : on migre.
static void rituelsCharger() {
  if (g_rituels) return;
  g_rituels = rituelsAllouer();
  if (!g_rituels) { Serial.println("[RITUELS] plus de memoire pour la liste"); return; }
  g_nbRituels = 0;
  prefs.begin("rituels", true);
  const bool presente = prefs.isKey("liste");
  const size_t len = presente ? prefs.getBytesLength("liste") : 0;
  char *texte = len ? (char *)malloc(len + 1) : nullptr;
  if (texte) texte[prefs.getBytes("liste", texte, len)] = 0;
  prefs.end();
  if (!presente) {
    g_nbRituels = rituelsMigrer(g_rituels);
    const bool ok = rituelsEnregistrer(g_rituels, g_nbRituels);
    Serial.printf("[RITUELS] premier demarrage : %d automatisations reprises de v2cfg%s\n",
                  g_nbRituels, ok ? "" : " (NVS pleine : migration refaite au prochain demarrage)");
  } else if (texte) {
    rituelsAnalyser(texte, g_rituels, g_nbRituels, false);
    Serial.printf("[RITUELS] %d rituel(s) charge(s)\n", g_nbRituels);
  } else {
    // Surtout PAS de migration : la liste existe, on n'a pas pu la lire.
    Serial.println("[RITUELS] liste NVS illisible (memoire) : aucun rituel jusqu'au prochain demarrage");
  }
  free(texte);
  faitsRelire();                  // redemarrage logiciel : ce qui a deja joue aujourd'hui
  faitsSauver();
}

// Horaires de priere du jour, en minutes locales depuis minuit, -1 si inconnus.
// MEME priorite que computeNextPrayer() : Mawaqit s'il a moins de 25 h, sinon
// le calcul (reglages fins compris). « 15 min apres Fajr » doit tomber 15 min
// apres l'adhan que la boite joue vraiment. computeNextPrayer() reste telle
// quelle : l'adhan ne depend en rien des rituels.
// Seule difference : un horaire Mawaqit illisible (lever du soleil absent de
// la reponse, par exemple) est complete par le calcul au lieu de manquer.
bool horairesDuJour(const DateTime &jourLocal, int minutes[6]) {
  for (int i = 0; i < 6; i++) minutes[i] = -1;
  if (!dateValide(jourLocal)) return false;
  static const char *const cles[6] = { "mq_fajr", "mq_sunrise", "mq_dhuhr", "mq_asr", "mq_maghrib", "mq_isha" };
  String mq[6];
  prefs.begin("adhancfg", true);
  for (int i = 0; i < 6; i++) mq[i] = prefs.getString(cles[i], "");
  const unsigned long sync = prefs.getULong("mq_sync_ts", 0);
  prefs.end();
  // mq_sync_ts est en UTC (ecrit depuis rtc.now()) : on compare de l'UTC a de
  // l'UTC, comme computeNextPrayer().
  const unsigned long maintenantUtc = heureUtc(jourLocal).unixtime();
  const unsigned long age = (sync > 0 && maintenantUtc >= sync) ? (maintenantUtc - sync) : 999999UL;
  const bool mqValide = mq[0].length() >= 5 && mq[5].length() >= 5 && age < 25UL * 3600UL;
  bool manque = !mqValide;
  if (mqValide) {
    for (int i = 0; i < 6; i++) {
      const char *t = mq[i].c_str();
      if (mq[i].length() >= 5 && isdigit((unsigned char)t[0]) && isdigit((unsigned char)t[1]) && t[2] == ':'
          && isdigit((unsigned char)t[3]) && isdigit((unsigned char)t[4])) {
        const int h = (t[0] - '0') * 10 + (t[1] - '0'), m = (t[3] - '0') * 10 + (t[4] - '0');
        if (h < 24 && m < 60) { minutes[i] = h * 60 + m; continue; }
      }
      manque = true;
    }
  }
  if (manque) {
    double t[6];
    int tz = 0;
    String src;
    if (computePrayerTimesForDate(jourLocal, t, tz, src)) {
      for (int i = 0; i < 6; i++) {
        if (minutes[i] >= 0 || isnan(t[i])) continue;
        const int v = (int)round(t[i]);             // arrondi a la minute, comme computeNextPrayer
        minutes[i] = ((v % 1440) + 1440) % 1440;
      }
    }
  }
  for (int i = 0; i < 6; i++) if (minutes[i] >= 0) return true;
  return false;
}

// Cache des horaires : relus au plus toutes les 10 min et au changement de
// jour (NVS + calcul flottant, inutile une fois par seconde).
static int           g_horaires[6] = { -1, -1, -1, -1, -1, -1 };
static int32_t       g_horairesJour = 0;
static unsigned long g_horairesMs = 0;
static void rituelsHoraires(const DateTime &maintenant, bool forcer) {
  const int32_t jour = cleJour(maintenant);
  if (!forcer && jour == g_horairesJour && millis() - g_horairesMs < 10UL * 60UL * 1000UL) return;
  horairesDuJour(maintenant, g_horaires);
  g_horairesJour = jour;
  g_horairesMs = millis();
}

// Minute de declenchement, SANS regarder les jours : -1 si l'horaire de la
// priere est inconnu ou si le decalage fait sortir de la journee.
static int rituelMinute(const Rituel &r, const int horaires[6]) {
  if (r.mode == 0) return r.h * 60 + r.m;
  const int p = horaires[r.priere];
  if (p < 0) return -1;
  const int t = p + r.decalage;
  return (t >= 0 && t < 1440) ? t : -1;
}
// Minute de declenchement AUJOURD'HUI (dow : 0 = dimanche, comme RTClib) :
// -1 aussi si aujourd'hui n'est pas coche.
static int rituelAujourdhui(const Rituel &r, int dow, const int horaires[6]) {
  if (!((r.jours >> dow) & 1)) return -1;
  return rituelMinute(r, horaires);
}

// ── [RITUELS] API ───────────────────────────────────────────────────────────
// Chaine JSON entre guillemets : guillemets, barres obliques inverses et
// caracteres de controle echappes ; l'UTF-8 (deja valide) passe tel quel.
static void jsonTexte(String &j, const char *s) {
  j += '"';
  for (const char *p = s; *p; p++) {
    const uint8_t c = (uint8_t)*p;
    if (c == '"' || c == '\\') { j += '\\'; j += (char)c; }
    else if (c == '\n') j += "\\n";
    else if (c == '\r') j += "\\r";
    else if (c == '\t') j += "\\t";
    else if (c < 0x20) { char e[8]; snprintf(e, sizeof(e), "\\u%04x", c); j += e; }
    else j += (char)c;
  }
  j += '"';
}

// Remplace toute la liste par `neuf` (n rituels), qui en devient le stockage ;
// l'ancienne est liberee. Le drapeau « deja joue aujourd'hui » suit
// l'identifiant tant que la minute de declenchement ne bouge pas (comparee
// sans les jours) : renommer, changer le volume, decocher puis recocher le jour
// ou desactiver puis reactiver un rituel deja joue ne le fait pas rejouer.
// Deplace, il repart de zero : il jouera a sa nouvelle heure, tout de suite si
// elle est passee depuis moins de 30 min (fenetre de rattrapage).
// Rend faux sans rien changer si la NVS refuse ; `neuf` reste a l'appelant.
static bool rituelsRemplacer(Rituel *neuf, int n) {
  const DateTime maintenant = localNow();
  if (dateValide(maintenant)) rituelsHoraires(maintenant, true);
  for (int i = 0; i < n; i++) {
    neuf[i].faitJour = 0;
    const Rituel *a = rituelParId(g_rituels, g_nbRituels, neuf[i].id);
    if (a && rituelMinute(*a, g_horaires) == rituelMinute(neuf[i], g_horaires)) neuf[i].faitJour = a->faitJour;
  }
  if (!rituelsEnregistrer(neuf, n)) return false;
  free(g_rituels);
  g_rituels = neuf;
  g_nbRituels = n;
  faitsSauver();
  return true;
}

// GET /api/rituels, sans jeton comme /api/azkarcoran : la liste, les horaires
// du jour et, pour chaque rituel, sa minute de declenchement aujourd'hui et
// s'il a deja joue. Tant que l'heure n'est pas fiable, tout ce qui depend de
// la date vaut -1 (« fait » vaut 0) : mieux vaut « inconnu » qu'une heure fausse.
void handleGetRituels() {
  rituelsCharger();
  const DateTime maintenant = localNow();
  const bool heureOk = timeUsable() && dateValide(maintenant);
  static const int inconnus[6] = { -1, -1, -1, -1, -1, -1 };
  int nowMin = -1, dow = 0;
  int32_t jour = 0;
  if (heureOk) {
    rituelsHoraires(maintenant, true);   // frais : Mawaqit ou ses reglages ont pu changer
    nowMin = maintenant.hour() * 60 + maintenant.minute();
    dow = maintenant.dayOfTheWeek();
    jour = cleJour(maintenant);
  }
  const int *hor = heureOk ? g_horaires : inconnus;
  size_t taille = 160;
  for (int i = 0; i < g_nbRituels; i++)
    taille += 240 + 2 * strlen(g_rituels[i].titre) + strlen(g_rituels[i].contenu) + strlen(g_rituels[i].repli);
  String j;
  j.reserve(taille);
  char b[200];
  snprintf(b, sizeof(b), "{\"version\":1,\"max\":%d,\"maintenant\":%d,\"horaires\":[%d,%d,%d,%d,%d,%d],\"rituels\":[",
           RITUELS_MAX, nowMin, hor[0], hor[1], hor[2], hor[3], hor[4], hor[5]);
  j += b;
  for (int i = 0; i < g_nbRituels; i++) {
    const Rituel &r = g_rituels[i];
    j += i ? ",{\"id\":" : "{\"id\":";
    jsonTexte(j, r.id);
    snprintf(b, sizeof(b), ",\"en\":%d,\"titre\":", r.en);
    j += b;
    jsonTexte(j, r.titre);
    snprintf(b, sizeof(b), ",\"mode\":%d,\"h\":%d,\"m\":%d,\"priere\":%d,\"decalage\":%d,\"jours\":%d,\"vol\":%d,\"contenu\":",
             r.mode, r.h, r.m, r.priere, r.decalage, r.jours, r.vol);
    j += b;
    jsonTexte(j, r.contenu);
    j += ",\"repli\":";
    jsonTexte(j, r.repli);
    snprintf(b, sizeof(b), ",\"aujourdhui\":%d,\"fait\":%d}",
             heureOk ? rituelAujourdhui(r, dow, g_horaires) : -1, (heureOk && r.faitJour == jour) ? 1 : 0);
    j += b;
  }
  j += "]}";
  server.send(200, "application/json", j);
}

// POST /api/rituels, jeton requis, corps text/plain, une ligne par rituel :
//   id|en|titre|mode|h|m|priere|decalage|jours|vol|contenu|repli
// Remplace TOUTE la liste (0 a 12 lignes ; corps vide = plus aucun rituel).
// Tout est valide avant de toucher a quoi que ce soit : a la premiere ligne
// fautive, 400 {"erreur":"ligne N : raison"} et rien ne change.
void handleSetRituels() {
  if (!requireApiKey()) return;
  rituelsCharger();
  // Envoye en formulaire (curl -d sans en-tete), le corps serait decoupe en
  // arguments par le serveur : on le lirait vide et on effacerait toute la
  // liste. On refuse plutot.
  if (!server.hasArg("plain") && server.clientContentLength() > 0) {
    server.send(400, "application/json", "{\"erreur\":\"corps attendu en text/plain\"}");
    return;
  }
  String corps = server.hasArg("plain") ? server.arg("plain") : String();
  Rituel *neuf = rituelsAllouer();
  if (!neuf || !g_rituels) {
    free(neuf);
    server.send(500, "application/json", "{\"erreur\":\"plus de memoire\"}");
    return;
  }
  // Un String vide n'a pas de tampon du tout (c_str() nul) : passe tel quel,
  // le corps vide ferait planter au lieu de vider la liste.
  char vide[1] = { 0 };
  int n = 0;
  const String erreur = rituelsAnalyser(corps.length() ? corps.begin() : vide, neuf, n, true);
  if (erreur.length()) {
    free(neuf);
    String j = "{\"erreur\":";
    jsonTexte(j, erreur.c_str());
    j += "}";
    server.send(400, "application/json", j);
    return;
  }
  if (!rituelsRemplacer(neuf, n)) {
    free(neuf);
    server.send(500, "application/json", "{\"erreur\":\"enregistrement impossible (memoire NVS pleine)\"}");
    return;
  }
  Serial.printf("[RITUELS] liste remplacee : %d rituel(s)\n", n);
  char b[32];
  snprintf(b, sizeof(b), "{\"ok\":true,\"n\":%d}", n);
  server.send(200, "application/json", b);
}

// Anciennes applications : /api/azkarcoran repond toujours, branche sur les
// rituels sabah, masaa, kahf et mulk.
// GET : exactement l'ancienne forme. Un rituel en mode priere donne sa minute
// du jour en h/m ; un rituel supprime depuis la nouvelle application apparait
// desactive, avec les anciens reglages par defaut.
void handleGetAzkarCoran() {
  rituelsCharger();
  const DateTime maintenant = localNow();
  if (timeUsable() && dateValide(maintenant)) rituelsHoraires(maintenant, true);
  String j = "{";
  for (int i = 0; i < 4; i++) {
    const RituelAncien &a = RITUELS_ANCIENS[i];
    const Rituel *r = rituelParId(g_rituels, g_nbRituels, a.id);
    int en = 0, mn = a.h * 60, vol = 20, jours = a.jours;
    if (r) {
      en = r->en; vol = r->vol; jours = r->jours;
      mn = r->h * 60 + r->m;
      if (r->mode == 1) { const int t = rituelMinute(*r, g_horaires); if (t >= 0) mn = t; }
    }
    char b[96];
    snprintf(b, sizeof(b), "%s\"%s\":{\"en\":%d,\"h\":%d,\"m\":%d,\"vol\":%d,\"days\":%d}",
             i ? "," : "", a.id, en, mn / 60, mn % 60, vol, jours);
    j += b;
  }
  j += "}";
  server.send(200, "application/json", j);
}

// POST : met a jour en, h, m, vol et days (cles sabah_en, sabah_h... comme
// avant ; une cle absente ne change rien) et repasse ces rituels en heure
// fixe, la seule que l'ancienne application connaisse. Un identifiant
// supprime depuis la nouvelle application est ignore.
void handleSetAzkarCoran() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  rituelsCharger();
  Rituel *neuf = rituelsAllouer();
  if (!neuf || !g_rituels) {
    free(neuf);
    server.send(500, "text/plain", "plus de memoire");
    return;
  }
  memcpy(neuf, g_rituels, g_nbRituels * sizeof(Rituel));
  const String b = getRequestBody();
  for (int i = 0; i < 4; i++) {
    Rituel *r = rituelParId(neuf, g_nbRituels, RITUELS_ANCIENS[i].id);
    if (!r) continue;
    auto champ = [&](const char *suffixe, int &v) -> bool {
      char k[24];
      snprintf(k, sizeof(k), "%s_%s", r->id, suffixe);
      const double d = parseJsonValue(b, k);
      if (isnan(d)) return false;
      v = (int)d;                                 // l'app envoie en/jours en entiers
      return true;
    };
    int v;
    bool touche = false;
    // La 3.0.48 ne bornait rien : ici on borne, un rituel doit rester valide.
    if (champ("en", v))   { r->en = v ? 1 : 0;              touche = true; }
    if (champ("h", v))    { r->h = constrain(v, 0, 23);     touche = true; }
    if (champ("m", v))    { r->m = constrain(v, 0, 59);     touche = true; }
    if (champ("vol", v))  { r->vol = constrain(v, 0, 30);   touche = true; }
    if (champ("days", v)) { r->jours = v & 0x7F;            touche = true; }
    if (touche) r->mode = 0;
  }
  if (!rituelsRemplacer(neuf, g_nbRituels)) {
    free(neuf);
    server.send(500, "text/plain", "enregistrement impossible (memoire NVS pleine)");
    return;
  }
  server.send(200, "text/plain", "OK");
}

void v2ListDir(File dir, String &out, bool &first) {
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    String nm = f.name();
    if (f.isDirectory()) {
      // On saute les dossiers caches ET /quran : les 456 sourates (4 recitateurs)
      // font timeout l'app + fragmentent la RAM. Le Coran se lit via des chemins
      // connus (lecteur dedie), pas via cette liste diagnostic.
      String p = f.path(); p.toLowerCase();
      if (!nm.startsWith(".") && !p.startsWith("/quran")) v2ListDir(f, out, first);
    }
    else {
      String low = nm; low.toLowerCase();
      if (low.endsWith(".mp3") || low.endsWith(".wav")) {
        if (!first) out += ",";
        out += "\"" + String(f.path()) + "\"";
        first = false;
      }
    }
    f.close();
  }
}
void handleAudioDelete() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  String path = server.arg("f");
  if (path.length() && SD.exists(path)) { SD.remove(path); server.send(200, "text/plain", "deleted"); }
  else server.send(404, "text/plain", "not found");
}

// Joue N'IMPORTE quel fichier par chemin (test azkar/coran a la demande).
// Renvoie la taille du fichier + si le decodeur a demarre -> diagnostic.
void handlePlayFile() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  String f = server.arg("f");
  if (!f.length()) { server.send(400, "text/plain", "missing f"); return; }
  if (!SD.exists(f)) { server.send(404, "application/json", "{\"error\":\"absent\",\"file\":\"" + f + "\"}"); return; }
  File fh = SD.open(f); uint32_t sz = fh ? (uint32_t)fh.size() : 0; if (fh) fh.close();
  String v = server.arg("volume");
  if (v.length()) audio.volume(constrain(v.toInt(), 0, 30));
  bool started = audio.playPath(f.c_str());
  if (started) isPlaying = true;
  String j = "{\"file\":\"" + f + "\",\"size\":" + String(sz) +
             ",\"started\":" + (started ? "true" : "false") + "}";
  server.send(200, "application/json", j);
}

// [FLUX] GET /api/audio/stream?url=https://...&repli=/quran/afs/001.mp3&volume=12
// Ecoute A LA DEMANDE d'un recitateur absent de la carte. `repli` (facultatif)
// est un fichier de la SD joue si le flux ne demarre pas ou se coupe.
// HTTPS uniquement : un flux en clair se laisse remplacer en route.
void handleAudioStream() {
  if (!requireApiKey()) return;
  String url = server.arg("url");
  String repli = server.arg("repli");
  if (!url.startsWith("https://") || url.length() > 300) {
    server.send(400, "application/json", "{\"error\":\"url https requise (300 caracteres max)\"}");
    return;
  }
  if (repli.length() && !SD.exists(repli)) {
    server.send(404, "application/json", "{\"error\":\"repli absent de la carte\",\"repli\":\"" + repli + "\"}");
    return;
  }
  String v = server.arg("volume");
  if (v.length()) audio.volume(constrain(v.toInt(), 0, 30));
  const int r = audio.playUrl(url.c_str(), repli.c_str());
  if (r) isPlaying = true;
  const char *source = r == 1 ? "flux" : r == 2 ? "repli" : "aucune";
  server.send(200, "application/json",
              String("{\"started\":") + (r ? "true" : "false") + ",\"source\":\"" + source + "\"}");
}

void handleAudioList() {
  String out = "[";
  bool first = true;
  File root = SD.open("/");
  if (root) { v2ListDir(root, out, first); root.close(); }
  out += "]";
  server.send(200, "application/json", out);
}

// Etat REEL de la veille du modem Wi-Fi, demande au pilote. Ne pas utiliser
// WiFi.getSleep() : il renvoie la valeur mise en cache par WiFi.setSleep().
static const char* wifiPsNom() {
  if (WiFi.status() != WL_CONNECTED) return "hors-ligne";
  wifi_ps_type_t ps;
  if (esp_wifi_get_ps(&ps) != ESP_OK) return "inconnu";
  return ps == WIFI_PS_NONE ? "aucune"
       : ps == WIFI_PS_MIN_MODEM ? "min_modem" : "max_modem";
}

// ── [MOSQUEE] Etat et reglages du mode demonstration ───────────────────────
// GET rend aussi les sujets MQTT exacts de CETTE carte : c'est ce que la page
// de controle doit connaitre, et il n'y a aucun autre moyen de les deviner.
void handleMosqueeGet() {
  if (!requireApiKey()) return;
  prefs.begin("adhancfg", true);
  String broker = prefs.getString("mqtt_broker", "");
  prefs.end();
  String j = "{\"actif\":" + String(demoActif ? "true" : "false")
           + ",\"volume_max\":" + String(demoVolumeMax)
           + ",\"delai_s\":" + String(demoDelaiS)
           + ",\"avant_priere_min\":" + String(demoAvantPriere)
           + ",\"apres_priere_min\":" + String(demoApresPriere)
           + ",\"broker\":\"" + broker + "\""
           + ",\"connecte\":" + String(mqtt.connected() ? "true" : "false")
           + ",\"device_id\":\"" + deviceIdHex() + "\""
           + ",\"prefixe\":\"adhanbox/" + deviceIdMqtt() + "\""
           + ",\"dernier_refus\":\"" + demoRefus + "\"}";
  server.send(200, "application/json", j);
}

void handleMosqueeSet() {
  if (!requireApiKey()) return;
  const String b = server.arg("plain");
  auto entier = [&](const char *cle, int defaut) {
    const int i = b.indexOf("\"" + String(cle) + "\"");
    if (i < 0) return defaut;
    const int d = b.indexOf(':', i);
    return (d < 0) ? defaut : (int)b.substring(d + 1).toInt();
  };
  const bool demoAvant = demoActif;
  if (b.indexOf("\"actif\"") >= 0) demoActif = (b.indexOf("\"actif\":true") >= 0);
  demoVolumeMax   = constrain(entier("volume_max", demoVolumeMax), 1, 30);
  demoDelaiS      = constrain(entier("delai_s", (int)demoDelaiS), 0, 600);
  demoAvantPriere = constrain(entier("avant_priere_min", (int)demoAvantPriere), 0, 120);
  demoApresPriere = constrain(entier("apres_priere_min", (int)demoApresPriere), 0, 240);
  // Le broker se regle par le meme appel : sans lui, rien ne peut arriver.
  const int ib = b.indexOf("\"broker\"");
  if (ib >= 0) {
    const int d = b.indexOf('"', b.indexOf(':', ib) + 1);
    const int f = b.indexOf('"', d + 1);
    if (d > 0 && f > d) {
      prefs.begin("adhancfg", false);
      prefs.putString("mqtt_broker", b.substring(d + 1, f));
      prefs.end();
      mqtt.disconnect();      // forcera une reconnexion sur le nouveau broker
    }
  }
  // Couper la demonstration DEBRANCHE aussi la boite du broker. Sans cela, tous
  // ceux qui ont scanne le QR connaissent l'identifiant de la carte et gardent
  // la main dessus, de n'importe ou dans le monde, une fois la boite rentree a
  // la maison - mais desormais sans les garde-fous, puisqu'ils ne s'appliquent
  // qu'en mode demonstration. Si l'appel fournit lui-meme un broker, c'est un
  // changement volontaire et on le respecte.
  if (demoAvant && !demoActif && ib < 0) {
    prefs.begin("adhancfg", false);
    prefs.remove("mqtt_broker");
    prefs.end();
    mqtt.disconnect();
    Serial.println("[MOSQUEE] demonstration coupee : broker efface, plus de pilotage a distance");
  }

  prefs.begin("adhancfg", false);
  prefs.putBool("demo_actif", demoActif);
  prefs.putInt("demo_vmax", demoVolumeMax);
  prefs.putInt("demo_delai", (int)demoDelaiS);
  // Les deux fenetres de silence autour des prieres s'enregistrent elles aussi.
  // Sans cela un redemarrage dans la mosquee - coupure de courant, mise a jour -
  // les ramenerait en silence a 5 et 20 minutes, et c'est justement le garde-fou
  // qui empeche un telephone de lancer un adhan pendant l'appel du muezzin.
  prefs.putInt("demo_avant", (int)demoAvantPriere);
  prefs.putInt("demo_apres", (int)demoApresPriere);
  prefs.end();
  Serial.printf("[MOSQUEE] mode %s, volume max %d, delai %lu s\n",
                demoActif ? "ACTIF" : "inactif", demoVolumeMax, (unsigned long)demoDelaiS);
  handleMosqueeGet();
}

// GET /api/bouton            -> etat du capteur tactile
// GET /api/bouton?actif=0|1  -> le coupe ou le rallume, et le retient
//
// [BOUTON] Cette route n'exige pas la cle d'API, a la difference des autres
// routes qui ecrivent. Elle existe pour qu'un client dont le capteur se
// declenche au son puisse le couper depuis le navigateur de son telephone : une
// fois la boite appairee, /api/device/info ne rend plus le jeton, et une mise a
// jour de l'application prendrait des jours. Elle ne lit rien, n'expose rien, et
// son seul effet est un booleen que la meme URL remet a 1.
void handleBouton() {
  if (server.hasArg("actif")) {
    boutonActif = (server.arg("actif").toInt() != 0);
    prefs.begin("adhancfg", false);
    prefs.putBool("btn_actif", boutonActif);
    prefs.end();
    Serial.printf("[BOUTON] capteur tactile %s\n", boutonActif ? "ACTIF" : "coupe");
  }
  char buf[96];
  snprintf(buf, sizeof(buf), "{\"bouton_actif\":%d,\"message\":\"Bouton tactile %s\"}",
           boutonActif ? 1 : 0, boutonActif ? "actif" : "desactive");
  server.send(200, "application/json", buf);
}

// Diagnostic : horloge SD reelle + debit de lecture (ko/s) + heap/PSRAM.
// Sert a savoir si la SD tient le 128 kbps (16 ko/s) ou pas.
void handleDiag() {
  const Coupure coupureAvant = g_coupure;   // le diagnostic va arreter la lecture : on garde la vraie cause
  stopPlay("diagnostic");  // mesure au repos (pas de contention SPI avec l'audio)
  g_coupure = coupureAvant;
  int kBs = audio.sdBenchKBs("/quran/afs/001.mp3", 256 * 1024);
  char buf[960];
  snprintf(buf, sizeof(buf),
    "{\"sd_clock_hz\":%lu,\"sd_read_kBs\":%d,\"need_kBs\":16,"
    "\"lecture_max_ms\":%lu,\"gels\":%lu,\"wifi_veille\":\"%s\","
    "\"gel_cpu_max_ms\":%lu,\"dma_ms\":%lu,\"dma_libre\":%lu,\"redemarrage\":\"%s\","
    "\"avant_plantage\":\"%s\",\"avant_plantage_info\":%lu,"
    "\"coupure\":\"%s\",\"coupure_fichier\":\"%s\",\"coupure_apres_ms\":%lu,\"coupure_pct\":%u,\"coupure_bouton_ms\":%lu,"
    "\"btn_actions\":%lu,\"btn_ignores\":%lu,\"btn_max_ms\":%lu,\"btn_niveau\":%d,"
    "\"bouton_actif\":%d,"
    "\"audio_tours\":%lu,\"audio_ecart_max_ms\":%lu,\"audio_sup_dma\":%lu,"
    "\"audio_n50_90\":%lu,\"audio_n90_200\":%lu,\"audio_n200_500\":%lu,\"audio_n500\":%lu,"
    "\"audio_pump_max_ms\":%lu,\"audio_tick_max_ms\":%lu,\"audio_http_max_ms\":%lu,"
    "\"audio_http_uri\":\"%s\","
    "\"free_heap\":%u,\"psram_size\":%u,\"psram_free\":%u}",
    (unsigned long)audio.sdClock(), kBs,
    (unsigned long)audio.benchMaxMs(), (unsigned long)audio.benchStalls(),
    wifiPsNom(),
    (unsigned long)audio.benchCpuMaxMs(), (unsigned long)g_blocage.dmaMs,
    (unsigned long)g_blocage.dmaLibre, raisonRedemarrage(),
    g_mietteAvant[0] ? g_mietteAvant : "-", (unsigned long)g_mietteAvantInfo,
    g_coupure.cause, g_coupure.fichier, (unsigned long)g_coupure.apresMs, (unsigned)g_coupure.positionPct, (unsigned long)g_coupure.boutonMs,
    (unsigned long)g_btnActions, (unsigned long)g_btnIgnores, (unsigned long)g_btnMaxMs, digitalRead(CONFIG_BUTTON_PIN),
    boutonActif ? 1 : 0,
    (unsigned long)g_blocage.tours, (unsigned long)(g_blocage.ecartMaxUs / 1000),
    (unsigned long)g_blocage.supDma,
    (unsigned long)g_blocage.n50_90, (unsigned long)g_blocage.n90_200,
    (unsigned long)g_blocage.n200_500, (unsigned long)g_blocage.n500,
    (unsigned long)(g_blocage.pumpMaxUs / 1000), (unsigned long)(g_blocage.tickMaxUs / 1000),
    (unsigned long)(g_blocage.httpMaxUs / 1000), g_blocage.httpUri,
    (unsigned)ESP.getFreeHeap(),
    (unsigned)ESP.getPsramSize(), (unsigned)ESP.getFreePsram());
  server.send(200, "application/json", buf);
}

// Sync de contenu : telecharge les fichiers MANQUANTS listes dans un manifeste
// texte (1 ligne = "chemin|url"). Permet d'ajouter des duaas/sons a distance.
String _syncMsg = "(idle)";   // diagnostic visible via /api/content/status
// [SYNCHRO] L'adhan a la priorite absolue sur la synchro. Quand une lecture
// demarre, elle leve _syncAbandon ; la tache de synchro s'arrete en quelques
// dizaines de ms, ferme le TLS et rend ses ~70 Ko de RAM interne AVANT que le
// coussin DMA ne soit dimensionne. Sans ca, mesure le 08/09/2026 : un adhan
// lance pendant un telechargement heritait d'un coussin de 46 ms et de 24
// tours au-dela. La synchro reprendra 2 min apres, et ne refera que le manque.
// (les variables partagees de la synchro sont declarees en tete de fichier,
//  avant la classe audio qui les utilise dans playPath)
static const char *V2_CONTENT_URL =
  "https://raw.githubusercontent.com/adelhanifiOne/adhanbox/main/audio_content.txt";

int v2SyncContent() {
  if (WiFi.status() != WL_CONNECTED) return -1;
#if ENABLE_BLE
  if (_bleActive) stopBLEProvisioning();   // libere la RAM BLE (~60KB) avant le TLS
#endif
  miette("synchro contenu");
  WiFiClientSecure cli; securiser(cli);   // [TLS] on verifie que c est bien GitHub
  HTTPClient http;
  if (!http.begin(cli, V2_CONTENT_URL)) return -1;
  http.setConnectTimeout(5000);
  http.setTimeout(15000);
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  int mc = http.GET();
  _syncMsg = "manifest=" + String(mc) + " heap=" + String(ESP.getFreeHeap());
  if (mc != 200) { http.end(); return -1; }
  String man = http.getString();
  http.end();
  if (_syncAbandon || audio.isRunning()) { _syncAFaire = true; _syncPasAvant = millis() + 120000UL; return 0; }

  // ── [SYNCHRO] Ce que cette boucle NE FAIT PLUS, et pourquoi ──────────────
  // Jusqu'en 3.0.19 elle ouvrait une connexion TLS pour CHAQUE fichier, lisait
  // le Content-Length, et si la taille sur la SD differait, EFFACAIT le fichier
  // puis le retelechargeait. Or cinq des six adhans precharges sur les cartes SD
  // n'ont plus la taille des fichiers du serveur (archive.org y a ajoute ~99 Ko
  // de balise ID3, le son est le meme). Consequence, mesuree le 08/09/2026 sur
  // une boite cliente : a CHAQUE demarrage connecte, 12 Mo retelecharges sur une
  // SD a 1 MHz, plusieurs minutes pendant lesquelles la RAM interne tombe a
  // 30 Ko et la SD sature d'ecritures. Un adhan dans cette fenetre crepite
  // (coussin DMA reduit a 46 ms) ou, en 3.0.17, plantait. Et un telechargement
  // rate (-10, ecriture SD) laissait l'adhan ABSENT : le Fajr manquait.
  //
  // Nouvelles regles :
  //  1. Un fichier PRESENT est laisse tel quel, sans aucune connexion. Seuls les
  //     fichiers ABSENTS sont telecharges. Le "reparateur de fichiers tronques"
  //     n'a plus de raison d'etre : voir 2.
  //  2. On telecharge dans <chemin>.part, et on ne renomme qu'une fois la taille
  //     verifiee. Un echec ne laisse ni fichier tronque, ni trou : l'ancien
  //     fichier, s'il existait, n'a jamais ete touche.
  //  3. On ecrit par morceaux de 4 Ko, et on S'ARRETE D'ECRIRE tant que l'audio
  //     joue : la SD n'est pas partageable, chaque ecriture de la synchro gelait
  //     les lectures du decodeur (gels de 100 a 300 ms mesures).
  static uint8_t morceau[4096];            // statique : pas sur la pile de la tache
  int added = 0, start = 0, echecs = 0;
  while (start < (int)man.length()) {
    int nl = man.indexOf('\n', start);
    String line = (nl < 0) ? man.substring(start) : man.substring(start, nl);
    start = (nl < 0) ? man.length() : nl + 1;
    line.trim();
    if (line.length() < 3 || line.startsWith("#")) continue;
    int bar = line.indexOf('|');
    if (bar < 0) continue;
    String path = line.substring(0, bar); path.trim();
    String url  = line.substring(bar + 1); url.trim();

    if (SD.exists(path)) { _syncMsg += " " + path + "=present"; continue; }   // regle 1

    // ── [SYNCHRO 3.0.53] Reprise par morceaux ─────────────────────────────
    // Mesure le 06/10/2026 sur une box reelle : CHAQUE telechargement HTTPS
    // s'arretait apres ~80 Ko (cinq enregistrements TLS), quel que soit
    // l'hebergeur (GitHub, puis Vercel), suivi de 60 s d'attente et d'un
    // abandon : aucune des 23 voix du 24/09 n'est jamais arrivee sur une box.
    // En attendant la cause exacte (journal serie), la synchro devient robuste
    // a une coupure : le .part est GARDE, chaque nouvelle connexion reprend la
    // ou la precedente s'est arretee (en-tete Range, reponse 206), et la
    // raison de la premiere coupure est notee dans _syncMsg, que l'on peut
    // lire sur toute box avec /api/content/status.
    // VERDICT du 06/10 au soir, grace a ce motif : « sd@81048 » sur chaque
    // fichier. Ce n'est pas le reseau : la CARTE SD refuse une ecriture apres
    // ~80 Ko d'affilee. Le pilote SPI du noyau n'attend que 500 ms qu'elle
    // soit prete (sdWait), et certaines cartes mettent plus longtemps a
    // programmer leur memoire apres une rafale. D'ou : f.flush() tous les
    // 32 Ko pour que la taille enregistree suive, et sur ecriture refusee on
    // ferme, on laisse la carte souffler, on relit la taille reelle du .part
    // et on reprend la ou elle en est vraiment (Range), au lieu d'abandonner.
    const String part = path + ".part";
    int written = 0;
    { File p = SD.open(part, FILE_READ); if (p) { written = p.size(); p.close(); } }
    // creer les dossiers parents un par un (/a puis /a/b etc.)
    for (int i = 1; i < (int)path.length(); i++) {
      if (path[i] == '/') {
        String d = path.substring(0, i);
        if (!SD.exists(d)) {
          if (!SD.mkdir(d)) { _syncMsg += "(mkdirFail:" + d + ")"; break; }
        }
      }
    }

    int total = -1, tentatives = 0, sansProgres = 0;
    bool ok = false;
    String motif;
    while (tentatives < 60 && !ok) {
      if (_syncAbandon || audio.isRunning()) break;
      tentatives++;
      WiFiClientSecure c2; securiser(c2);   // [TLS] idem pour chaque fichier
      HTTPClient h2;
      if (!h2.begin(c2, url)) { motif = "beginFail"; break; }
      h2.setConnectTimeout(15000);
      h2.setTimeout(15000);
      h2.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
      if (written > 0) h2.addHeader("Range", "bytes=" + String(written) + "-");
      int gc = h2.GET();
      if (gc == 200 && written > 0) { written = 0; SD.remove(part); }   // serveur sans Range : on repart de zero
      if (gc != 200 && gc != 206) { motif = "http" + String(gc); h2.end(); break; }
      const int taille = h2.getSize();         // 200 : tout ; 206 : ce qui reste
      if (taille > 0) total = written + taille;
      File f = SD.open(part, written > 0 ? FILE_APPEND : FILE_WRITE);
      if (!f) { motif = "openFail"; h2.end(); break; }
      WiFiClient *flux = h2.getStreamPtr();
      const int depart = written;
      bool sdRefuse = false, silence = false;
      unsigned long dernierOctet = millis();
      while (total < 0 || written < total) {
        if (_syncAbandon || audio.isRunning()) break;             // regle 3 : l'adhan d'abord
        if (!h2.connected() && !flux->available()) break;        // connexion fermee
        size_t dispo = flux->available();
        if (!dispo) {
          if (millis() - dernierOctet > 15000UL) { silence = true; break; }   // 15 s sans un octet : connexion morte
          vTaskDelay(pdMS_TO_TICKS(20));
          continue;
        }
        int n = flux->read(morceau, dispo > sizeof(morceau) ? sizeof(morceau) : dispo);
        if (n <= 0) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        if ((int)f.write(morceau, n) != n) { sdRefuse = true; break; }   // la SD a refuse
        written += n; dernierOctet = millis();
        if ((written & 0x7FFF) < n) f.flush();   // tous les 32 Ko : la taille sur la carte suit
        vTaskDelay(1);                          // laisse respirer loop() et l'audio
      }
      f.close();
      char err[80] = "";
      c2.lastError(err, sizeof(err));
      h2.end();
      if (total > 0 && written >= total && !sdRefuse) { ok = true; break; }
      if (_syncAbandon || audio.isRunning()) break;
      if (sdRefuse) {
        // La carte a refuse : elle finit d'ecrire. On la laisse souffler, de plus
        // en plus longtemps (0,8 s puis 1,6, 3,2, 6,4 s : mesure le 06/10, 9 fichiers
        // sur 23 echouaient encore avec 0,8 s fixe), puis on repart de ce qu'elle a
        // REELLEMENT enregistre (taille du .part).
        vTaskDelay(pdMS_TO_TICKS(800UL << (sansProgres < 3 ? sansProgres : 3)));
        int reel = 0;
        { File p = SD.open(part, FILE_READ); if (p) { reel = p.size(); p.close(); } }
        if (motif.length() == 0) motif = "sd@" + String(written) + "->" + String(reel);
        written = reel;
      } else if (motif.length() == 0) {       // la premiere coupure dit pourquoi
        motif = String(silence ? "silence15s@" : "coupure@") + String(written);
        if (err[0]) motif += String("[") + err + "]";
      }
      if (written <= depart) { if (++sansProgres >= 6) break; }   // six connexions sans avancer : inutile d'insister
      else sansProgres = 0;
      vTaskDelay(pdMS_TO_TICKS(300));
    }

    if (ok) {
      if (!SD.rename(part, path)) { SD.remove(part); _syncMsg += " " + path + "=renameFail"; continue; }
      added++;
      _syncMsg += " " + path + "=ok(" + String(written) + ")";
      if (tentatives > 1) _syncMsg += "/" + String(tentatives) + "cx" + (motif.length() ? ":" + motif : String(""));
      Serial.printf("[sync] + %s (%d octets, %d connexion(s))\n", path.c_str(), written, tentatives);
      continue;
    }
    // Echec : le .part reste en place, la prochaine synchro reprendra au meme octet.
    if (_syncAbandon || audio.isRunning()) {
      _syncAFaire = true; _syncPasAvant = millis() + 120000UL;   // on reviendra
      Serial.printf("[sync] %s suspendu a %d octets pour laisser jouer l'adhan, reprise dans 2 min\n", path.c_str(), written);
      return added;
    }
    echecs++;
    _syncMsg += " " + path + "=ECHEC(" + String(written) + "/" + String(total) + ")" + (motif.length() ? ":" + motif : String(""));
    Serial.printf("[sync] ECHEC %s a %d/%d octets : %s (le .part est garde)\n", path.c_str(), written, total, motif.c_str());
  }
  Serial.printf("[sync] %d fichier(s) ajoute(s), %d en echec\n", added, echecs);
  // Des fichiers manquent encore : on repasse dans 2 min, au plus six passes
  // par demarrage. Avant, il fallait rebrancher la box pour qu'elle reessaie
  // (mesure le 06/10 : 14 voix sur 23 en une passe, les .part gardes font
  // repartir les autres de la ou elles en sont).
  static int passes = 0;
  passes++;
  if (echecs > 0 && passes < 6) {
    _syncAFaire = true; _syncPasAvant = millis() + 120000UL;
    _syncMsg += " (nouvelle passe dans 2 min, " + String(passes) + "/6)";
    Serial.printf("[sync] %d fichier(s) en echec : nouvelle passe dans 2 min (%d/6)\n", echecs, passes);
  }
  return added;
}
// Synchro lancee en TACHE DE FOND (sinon le download bloque le serveur HTTP
// + watchdog sur les gros fichiers). L'app interroge /api/content/status.
// _syncRunning : declare en tete de fichier, avec les autres variables de synchro
static volatile int  _syncAdded   = 0;
void _v2SyncTask(void*) {
  _syncRunning = true;
  _syncAdded = v2SyncContent();
  _syncRunning = false;
  vTaskDelete(nullptr);
}
void handleContentSync() {
  if (!requireApiKey()) return;  // [SECU] auth requise
  if (!_syncRunning) {
    _syncAdded = 0;
    xTaskCreate(_v2SyncTask, "v2sync", 32768, nullptr, 1, nullptr);  // stack large (TLS)
  }
  char buf[64];
  snprintf(buf, sizeof(buf), "{\"status\":\"%s\"}", _syncRunning ? "running" : "started");
  server.send(200, "application/json", buf);
}
void handleContentStatus() {
  String j = "{\"running\":" + String(_syncRunning ? "true" : "false") +
             ",\"added\":" + String(_syncAdded) +
             ",\"msg\":\"" + _syncMsg + "\"}";
  server.send(200, "application/json", j);
}

// ── [SD TEST] Banc d'ecriture de la carte SD, par le reseau (3.0.54) ────────
// POST /api/sd/test?ko=2048 (cle API) : ecrit N Ko dans /sdtest.bin par
// morceaux de 4 Ko, compte les REFUS de la carte (ecriture partielle : la carte
// est restee occupee plus de 500 ms, la limite du pilote du core), note le
// morceau le plus lent et les positions des refus, relit tout en verifiant
// chaque octet, puis supprime le fichier. GET /api/sd/test : le resultat.
// POST /api/sd/test?url=https://... : meme chose mais avec un VRAI
// telechargement TLS comme source, pour reproduire la synchro a la demande
// (Wi-Fi + TLS + carte en meme temps) ; la relecture rend un CRC32 a comparer
// a l'original. Ecrit le 07/10/2026 pour departager carte SD et carte-mere
// sans ouvrir le boitier : sur DCFE77F61B44, une voix de 2,8 Mo avait demande
// 8 connexions avec une carte neuve, alors que 512 Ko generes passaient sans
// un refus. Sert aussi au banc avant livraison.
String _sdTestMsg = "null";
String _sdTestUrl;              // vide : contenu genere ; sinon : telechargement reel
// Compteurs du pilote SD instrumente (outils_production/sd_diskio_diag.py) :
// symboles faibles, le firmware se compile et tourne aussi sur un core non
// patche (le test rend alors "diag":null).
extern "C" {
  extern volatile uint32_t sd_diag_echecs __attribute__((weak));
  extern volatile uint32_t sd_diag_secteur __attribute__((weak));
  extern volatile uint32_t sd_diag_busy_max_ms __attribute__((weak));
  extern volatile uint8_t  sd_diag_etape __attribute__((weak));
  extern volatile uint8_t  sd_diag_token __attribute__((weak));
}
static inline bool sdDiagDispo() { return &sd_diag_echecs != nullptr; }
static String sdDiagJson() {
  if (!sdDiagDispo()) return "null";
  char b[120];
  snprintf(b, sizeof(b), "{\"echecs\":%lu,\"etape\":%u,\"token\":\"0x%02x\",\"secteur\":%lu,\"busy_max_ms\":%lu}",
           (unsigned long)sd_diag_echecs, (unsigned)sd_diag_etape, (unsigned)sd_diag_token,
           (unsigned long)sd_diag_secteur, (unsigned long)sd_diag_busy_max_ms);
  return String(b);
}
int _sdTestKo = 2048;
static inline uint8_t sdTestOctet(uint32_t i) {   // contenu fonction de la position : reprise facile
  uint32_t x = i * 2654435761UL; x ^= x >> 15;
  return (uint8_t)(x ^ (x >> 8));
}
static inline uint32_t sdTestCrc(uint32_t crc, uint8_t o) {
  crc ^= o;
  for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1UL)));
  return crc;
}
void _sdTestTask(void*) {
  _sdTestRunning = true;
  static uint8_t buf[4096];
  const char *chemin = "/sdtest.bin";
  const bool enLigne = _sdTestUrl.length() > 0;
  uint32_t total = enLigne ? 0 : (uint32_t)_sdTestKo * 1024UL;
  uint32_t ecrit = 0, refus = 0, pireMs = 0, lu = 0, erreurs = 0, perdus = 0, crc = 0xFFFFFFFFUL;
  int http = 0;
  String positions, motif;
  WiFiClientSecure *c2 = nullptr; HTTPClient *h2 = nullptr; WiFiClient *flux = nullptr;
  unsigned long dernierOctet = millis();
  if (sdDiagDispo()) { sd_diag_echecs = 0; sd_diag_etape = 0; sd_diag_token = 0; sd_diag_secteur = 0; sd_diag_busy_max_ms = 0; }
  if (enLigne) {
    c2 = new WiFiClientSecure(); securiser(*c2); h2 = new HTTPClient();
    if (!h2->begin(*c2, _sdTestUrl)) motif = "beginFail";
    else {
      h2->setConnectTimeout(15000); h2->setTimeout(15000);
      h2->setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
      http = h2->GET();
      if (http != 200) motif = "http" + String(http);
      else { total = h2->getSize() > 0 ? (uint32_t)h2->getSize() : 0; flux = h2->getStreamPtr(); }
    }
  }
  SD.remove(chemin);
  unsigned long t0 = millis();
  File f;
  if (motif.length() == 0) { f = SD.open(chemin, FILE_WRITE); if (!f) motif = "openFail"; }
  bool rejouer = false; uint32_t n = 0;
  while (f && (enLigne ? (total == 0 || ecrit + perdus < total) : ecrit < total)) {
    if (_syncAbandon || audio.isRunning()) { motif = "interrompu(lecture)"; break; }
    if (!rejouer) {
      if (enLigne) {
        if (!h2->connected() && !flux->available()) { if (total == 0) total = ecrit + perdus; break; }   // fin du flux
        const size_t dispo = flux->available();
        if (!dispo) {
          if (millis() - dernierOctet > 15000UL) { motif = "silence15s"; break; }
          vTaskDelay(pdMS_TO_TICKS(20)); continue;
        }
        const int lus = flux->read(buf, dispo > sizeof(buf) ? sizeof(buf) : dispo);
        if (lus <= 0) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        n = (uint32_t)lus; dernierOctet = millis();
      } else {
        n = (total - ecrit) < sizeof(buf) ? (total - ecrit) : sizeof(buf);
        for (uint32_t i = 0; i < n; i++) buf[i] = sdTestOctet(ecrit + i);
      }
    }
    rejouer = false;
    const unsigned long a = millis();
    const size_t w = f.write(buf, n);
    const unsigned long d = millis() - a;
    if (d > pireMs) pireMs = d;
    if (w == n) {
      ecrit += n;
      if ((ecrit & 0x7FFF) < n) f.flush();   // tous les 32 Ko, comme la synchro
      vTaskDelay(1);
      continue;
    }
    // Refus : la carte est restee occupee au-dela des 500 ms du pilote. On la
    // laisse finir, on relit ce qu'elle a vraiment garde, on repart de la.
    refus++;
    f.close();
    vTaskDelay(pdMS_TO_TICKS(800));
    uint32_t reel = 0;
    { File p = SD.open(chemin, FILE_READ); if (p) { reel = p.size(); p.close(); } }
    if (positions.length() < 400) {
      positions += String(positions.length() ? "," : "") + String(ecrit) + ">" + String(reel);
      if (sdDiagDispo()) {   // etape et reponse de la carte pour CE refus
        char e[16]; snprintf(e, sizeof(e), "@e%u:%02x", (unsigned)sd_diag_etape, (unsigned)sd_diag_token);
        positions += e;
      }
    }
    if (enLigne) {
      // Le flux ne revient pas en arriere : ce que la carte a laisse tomber
      // AVANT ce morceau est perdu pour le fichier ; le morceau, lui, est rejoue.
      perdus += (ecrit > reel) ? (ecrit - reel) : 0;
      rejouer = true;
    }
    ecrit = reel;
    if (refus >= 50) { motif = "tropDeRefus"; break; }
    f = SD.open(chemin, FILE_APPEND);
    if (!f) { motif = "reopenFail"; break; }
  }
  if (f) f.close();
  if (h2) { h2->end(); delete h2; }
  if (c2) delete c2;
  const unsigned long dureeEcr = millis() - t0;
  // Relecture : chaque octet compare a ce qu'on a voulu ecrire (contenu
  // genere), CRC32 dans tous les cas.
  t0 = millis();
  File r = SD.open(chemin, FILE_READ);
  if (r) {
    const uint32_t taille = r.size();
    while (lu < taille) {
      const int m = r.read(buf, sizeof(buf));
      if (m <= 0) break;
      for (int i = 0; i < m; i++) {
        if (!enLigne && buf[i] != sdTestOctet(lu + i)) erreurs++;
        crc = sdTestCrc(crc, buf[i]);
      }
      lu += m;
      vTaskDelay(1);
    }
    r.close();
  } else if (motif.length() == 0) motif = "relectureFail";
  crc ^= 0xFFFFFFFFUL;
  const unsigned long dureeLec = millis() - t0;
  SD.remove(chemin);
  char crcTxt[12]; snprintf(crcTxt, sizeof(crcTxt), "%08lx", (unsigned long)crc);
  _sdTestMsg = String("{\"mode\":\"") + (enLigne ? "ligne" : "genere") + "\",\"ko\":" + String(_sdTestKo) +
               ",\"total\":" + String(total) + ",\"http\":" + String(http) +
               ",\"ecrit\":" + String(ecrit) + ",\"perdus\":" + String(perdus) + ",\"refus\":" + String(refus) +
               ",\"pire_ms\":" + String(pireMs) + ",\"ecriture_s\":" + String(dureeEcr / 1000.0, 1) +
               ",\"ko_par_s\":" + String(dureeEcr ? (ecrit / 1024.0) / (dureeEcr / 1000.0) : 0.0, 1) +
               ",\"lu\":" + String(lu) + ",\"erreurs\":" + String(erreurs) + ",\"crc32\":\"" + crcTxt +
               "\",\"lecture_s\":" + String(dureeLec / 1000.0, 1) +
               ",\"positions\":\"" + positions + "\",\"motif\":\"" + motif + "\",\"diag\":" + sdDiagJson() + "}";
  Serial.printf("[sdtest] %s\n", _sdTestMsg.c_str());
  _sdTestRunning = false;
  vTaskDelete(nullptr);
}
void handleSdTest() {
  if (server.method() == HTTP_POST) {
    if (!requireApiKey()) return;  // [SECU] auth requise
    if (_sdTestRunning) { server.send(409, "application/json", "{\"erreur\":\"test deja en cours\"}"); return; }
    if (_syncRunning || audio.isRunning()) { server.send(409, "application/json", "{\"erreur\":\"synchro ou lecture en cours\"}"); return; }
    int ko = server.hasArg("ko") ? server.arg("ko").toInt() : 2048;
    if (ko < 64) ko = 64;
    if (ko > 16384) ko = 16384;
    _sdTestKo = ko; _sdTestMsg = "null";
    _sdTestUrl = server.hasArg("url") ? server.arg("url") : String();
    // En ligne : pile large pour TLS, comme la synchro
    if (xTaskCreate(_sdTestTask, "sdtest", _sdTestUrl.length() ? 32768 : 8192, nullptr, 1, nullptr) != pdPASS) {
      _sdTestMsg = "{\"erreur\":\"tache non creee\"}";
      server.send(500, "application/json", _sdTestMsg);
      return;
    }
    server.send(200, "application/json", "{\"status\":\"started\",\"ko\":" + String(ko) + ",\"mode\":\"" + (_sdTestUrl.length() ? "ligne" : "genere") + "\"}");
    return;
  }
  server.send(200, "application/json", "{\"running\":" + String(_sdTestRunning ? "true" : "false") + ",\"resultat\":" + _sdTestMsg + "}");
}

// ── [RITUELS] Planificateur ─────────────────────────────────────────────────
// Appele une fois par seconde par v2Tick(), heure fiable et son libre. Lance au
// plus UN rituel par appel : si deux sont dus, le second part a la fin du
// premier, la fenetre de rattrapage le couvre.
// Fenetre de rattrapage : un rituel dont l'heure tombe pendant un adhan (ou
// n'importe quelle lecture) part des que le son se libere, jusqu'a 30 min
// apres. En 3.0.48 il fallait etre libre a la minute exacte : un adhan a cette
// minute-la faisait sauter les azkar de la journee.
#define RITUEL_RATTRAPAGE_MIN 30
static void rituelsTick() {
  if (!g_rituels || !g_nbRituels) return;
  // Fin de lecture pas encore traitee par loop() : la duaa doit s'enchainer
  // derriere l'adhan avant qu'un rituel ne prenne la place.
  if (isPlaying) return;
  const DateTime maintenant = localNow();
  if (!dateValide(maintenant)) return;
  // Adhan attendu dans la minute : on le laisse passer plutot que de lancer un
  // rituel qu'il couperait net (« 0 min apres Maghrib » tombe pile dessus).
  // Le rattrapage jouera le rituel apres l'adhan et sa duaa.
  if (scheduledPrayerIndex > 0) {
    const int32_t avant = (int32_t)(scheduledPrayerTime.unixtime() - maintenant.unixtime());
    if (avant > -120 && avant <= 60) return;
  }
  rituelsHoraires(maintenant, false);
  const int32_t jour = cleJour(maintenant);
  const int nowMin = maintenant.hour() * 60 + maintenant.minute();
  const int dow = maintenant.dayOfTheWeek();
  int choisi = -1, tChoisi = 0;
  for (int i = 0; i < g_nbRituels; i++) {
    const Rituel &r = g_rituels[i];
    if (!r.en || r.faitJour == jour) continue;
    const int t = rituelAujourdhui(r, dow, g_horaires);
    if (t < 0 || nowMin < t || nowMin >= t + RITUEL_RATTRAPAGE_MIN) continue;
    if (choisi < 0 || t < tChoisi) { choisi = i; tChoisi = t; }   // le plus en retard d'abord
  }
  if (choisi < 0) return;
  Rituel &r = g_rituels[choisi];
  r.faitJour = jour;               // AVANT de jouer : un echec ne doit jamais boucler,
  faitsSauver();                   // meme s'il fait redemarrer la carte
  // Un flux peut bloquer loop() une vingtaine de secondes (connexion, reponse,
  // precharge, etiquette ID3), et la synchro NTP a pu en prendre 8 juste avant
  // dans ce meme tour : on repart avec les 30 s entieres du chien de garde.
  if (_wdtArmed) esp_task_wdt_reset();
  audio.volume(r.vol);
  const bool flux = strncmp(r.contenu, "https://", 8) == 0;
  const int res = flux ? audio.playUrl(r.contenu, r.repli[0] ? r.repli : nullptr)
                       : (audio.playPath(r.contenu) ? 1 : 0);
  Serial.printf("[RITUELS] %s declenche a %02d:%02d (%s)\n", r.id, maintenant.hour(), maintenant.minute(),
                !res ? "aucune" : !flux ? "sd" : res == 1 ? "flux" : "repli");
  if (res) {
    shouldPlayDuaaAfterAdhan = false;   // un rituel n'appelle pas de duaa
    adhanTrackBeforeDuaa = 0;
    g_lectureRituel = true;
    const size_t n = sizeof(g_rituelFichiers[0]) - 1;
    strncpy(g_rituelFichiers[0], flux ? "" : r.contenu, n); g_rituelFichiers[0][n] = 0;
    strncpy(g_rituelFichiers[1], r.repli, n);               g_rituelFichiers[1][n] = 0;
    g_rituelGenFlux = (flux && res == 1) ? audio.genFlux() : 0;
    isPlaying = true;
  } else {
    // Rien ne joue (fichier absent, SD muette, flux sans repli) : on rend tout
    // de suite son volume a la boite, la prochaine lecture partirait sinon a
    // celui du rituel.
    prefs.begin("adhancfg", true);
    const int vol = constrain(prefs.getInt("volume", 20), 0, 30);
    prefs.end();
    audio.volume(vol);
  }
}

// Scheduler appele depuis loop() : rituels + sync de contenu
void v2Tick() {
  static bool inited = false, synced = false;
  static unsigned long lastCheck = 0;
  if (!inited) { rituelsCharger(); inited = true; }
  // Sync auto au boot, en tache de fond, mais pas dans la premiere minute : le
  // TLS et la pile de 32 Ko de la tache pesent lourd, on laisse d'abord passer
  // l'appairage, une eventuelle mise a jour, et un adhan qui tomberait pile.
  if (_syncAFaire && WiFi.status() == WL_CONNECTED && millis() > 60000UL
      && (long)(millis() - _syncPasAvant) >= 0 && !audio.isRunning() && !_syncRunning) {
    _syncAFaire = false; synced = true;
    xTaskCreate(_v2SyncTask, "v2sync", 32768, nullptr, 1, nullptr);
  }
  if (millis() - lastCheck < 1000) return;              // 1x / s
  lastCheck = millis();
  if (!timeUsable()) return;   // [COUPURES] heure inconnue -> pas d'automatisations
  if (audio.isRunning()) return;
  rituelsTick();               // [RITUELS]
}
// ======================= fin module V2 =======================

void setup() {
  // [PLANTAGE] Relire la miette AVANT tout : c'est le seul instant ou elle
  // porte encore ce que faisait la carte au moment de mourir.
  if (g_mietteMagic == MIETTE_MAGIC) {
    strncpy(g_mietteAvant, g_miette, sizeof(g_mietteAvant) - 1);
    g_mietteAvant[sizeof(g_mietteAvant) - 1] = 0;
    g_mietteAvantInfo = g_mietteInfo;
  }
  g_mietteMagic = 0;
  miette("demarrage");
#if ARDUINO_USB_CDC_ON_BOOT && ARDUINO_USB_MODE
  // [BANC] Le port USB natif (HWCDC) n'a que 256 octets de tampon d'emission,
  // et comme le delai d'attente est a zero (voir plus bas), tout ce qui
  // deborde est ABANDONNE sur-le-champ. Le 07/09/2026, la reponse t:diag
  // enrichie (~380 caracteres) arrivait au banc coupee a 250 : 250 + 6 de
  // marqueur <BANC> = 256. Avec 2 Ko, une reponse de banc tient entiere meme
  // derriere un paquet de traces pas encore parties.
  // IMPERATIVEMENT AVANT Serial.begin() : begin() ne cree le tampon que s'il
  // n'existe pas encore, alors que setTxBufferSize() appele APRES supprime le
  // tampon en service pour en recreer un, sous le nez de l'interruption
  // d'emission. La 3.0.14 le faisait apres, et la carte ne repondait plus.
  Serial.setTxBufferSize(2048);
#endif
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  // [BANC] Serial passe par l'USB (CDCOnBoot=cdc) pour que le banc de
  // production pilote la carte par le cable. Mais un boitier chez un client
  // tourne SANS cable : sans ce zero, chaque Serial.print attendrait un hote
  // qui ne viendra jamais. A zero, les traces sont simplement perdues.
  Serial.setTxTimeoutMs(0);
#endif
  delay(100);
  Serial.println("AdhanBox V3 firmware v3.0.4 starting...");

  // [SECU] Watchdog materiel : on REGLE juste le timeout ici (30s, reboot sur
  // panic) et on DESABONNE les taches idle. L'abonnement de la tache loop() se
  // fait dans loop() lui-meme (1re iteration) -> setup(), meme long (WiFi, NTP,
  // provisioning BLE 5 min), ne peut JAMAIS declencher le watchdog.
  {
    esp_task_wdt_config_t wdtCfg = { .timeout_ms = 30000, .idle_core_mask = 0, .trigger_panic = true };
    esp_task_wdt_reconfigure(&wdtCfg);
  }

  pinMode(CONFIG_BUTTON_PIN, INPUT_PULLUP);

  // Charge les preferences NVS
  prefs.begin("adhancfg", true);
  int storedVol = prefs.getInt("volume", 20);
  forcePlayTrack1 = prefs.getBool("force_t1", false);
  ledBrightness = prefs.getInt("brightness", 50);
  ledScenario = prefs.getInt("led_scenario", 8);
  ledCustomActive = prefs.getBool("led_custom", false);
  g_bruitPermis = prefs.getBool("bruit_ok", false);          // [BRUIT BLANC]
  g_bruitVol    = constrain(prefs.getInt("bruit_vol", BRUIT_VOLUME_DEFAUT), 0, 30);
  boutonActif   = prefs.getBool("btn_actif", true);          // [BOUTON] capteur tactile
  demoActif     = prefs.getBool("demo_actif", false);        // [MOSQUEE]
  demoVolumeMax = constrain(prefs.getInt("demo_vmax", 15), 1, 30);
  demoDelaiS    = (uint32_t)constrain(prefs.getInt("demo_delai", 45), 0, 600);
  demoAvantPriere = (uint16_t)constrain(prefs.getInt("demo_avant", 0), 0, 120);
  demoApresPriere = (uint16_t)constrain(prefs.getInt("demo_apres", 0), 0, 240);
  ledCustomR = (uint8_t)prefs.getInt("led_cr", 255);
  ledCustomG = (uint8_t)prefs.getInt("led_cg", 200);
  ledCustomB = (uint8_t)prefs.getInt("led_cb", 0);
  prefs.end();
#if BRUIT_BLANC_DEFAUT
  // [BRUIT BLANC] Pose l'autorisation une fois pour toutes : cette box la gardera
  // meme avec un firmware du parc compile sans ce reglage.
  if (!g_bruitPermis) {
    prefs.begin("adhancfg", false);
    g_bruitPermis = prefs.putBool("bruit_ok", true) > 0;
    prefs.end();
  }
#endif

  // Initialise audio I2S + microSD
  if (audio.begin()) {
    audio.demarrerPompe();
    storedVol = constrain(storedVol, 0, 30);
    audio.volume(storedVol);
    Serial.printf("[Audio] Volume initial : %d\n", storedVol);
    Serial.printf("[Audio] forcePlayTrack1 = %s\n", forcePlayTrack1 ? "ON" : "OFF");
  }

  // Bus I2C (Wire) : RTC RX-8025T + IP5306
  // SDA -> GPIO5, SCL -> GPIO4
  // Proper I2C bus recovery: master drives both lines, clocks SCL 9 times
  // to force any stuck slave to release SDA, then generates a real STOP condition.
  pinMode(4, OUTPUT);
  digitalWrite(5, HIGH);  // SDA driven HIGH by master
  pinMode(5, OUTPUT);
  digitalWrite(4, HIGH);  // SCL HIGH
  delayMicroseconds(10);
  for (int i = 0; i < 9; i++) {
    digitalWrite(4, LOW);
    delayMicroseconds(5);  // SCL falling
    digitalWrite(4, HIGH);
    delayMicroseconds(5);  // SCL rising
  }
  // Real STOP: SDA LOW while SCL HIGH, then SDA HIGH
  digitalWrite(5, LOW);
  delayMicroseconds(5);
  digitalWrite(4, HIGH);
  delayMicroseconds(5);  // SCL already high
  digitalWrite(5, HIGH);
  delayMicroseconds(5);  // SDA rising edge = STOP
  pinMode(4, INPUT_PULLUP);
  pinMode(5, INPUT_PULLUP);
  delay(10);

  Wire.begin(/*sda=*/5, /*scl=*/4);
  // Reinforce internal pull-ups explicitly (ESP-IDF level, ~45 kΩ)
  gpio_set_pull_mode((gpio_num_t)4, GPIO_PULLUP_ONLY);
  gpio_set_pull_mode((gpio_num_t)5, GPIO_PULLUP_ONLY);
  delay(50);
  Serial.println("I2C bus initialized: SDA=GPIO5, SCL=GPIO4");
  scanI2CBusAndReport();
  probeIP5306();

  // [V3] RTC Epson RX-8025T (et non un DS3231 : voir rx8025t.h)
  rtcPresent = rtc.begin();
  if (!rtcPresent) {
    Serial.println("RTC RX-8025T introuvable. Verifier VCC/GND/SDA/SCL et l alimentation.");
  } else {
    if (rtc.lostPower()) {
      // [COUPURES] restaure la derniere heure sauvegardee ; sans sauvegarde,
      // heure de compilation MAIS adhans suspendus jusqu'a NTP.
      prefs.begin("adhancfg", true);
      uint32_t lastEpoch = prefs.getULong("last_epoch", 0);
      prefs.end();
      if (lastEpoch > 1700000000UL) {
        rtc.adjust(DateTime(lastEpoch));
        _timeApprox = true;
        Serial.printf("RTC lost power -> heure restauree (approximative): %lu\n", (unsigned long)lastEpoch);
      } else {
        // Heure de compilation = heure LOCALE ; le RTC attend de l'UTC. La
        // conversion utilise le fuseau par defaut (France) car les preferences
        // ne sont pas encore lues a ce stade : approximation assumee, l'heure
        // est de toute facon marquee non fiable et les adhans sont suspendus.
        rtc.adjust(heureUtc(DateTime(F(__DATE__), F(__TIME__))));
        Serial.println("RTC lost power, AUCUNE sauvegarde -> ADHANS SUSPENDUS jusqu'a NTP.");
      }
    } else {
      _timeTrusted = true;
    }
    // [HEURE] Boitiers deja en circulation : le RTC porte l'heure LOCALE, on la
    // ramene en UTC une bonne fois. Placee ICI, apres la restauration eventuelle
    // depuis last_epoch (qui reproduit l'ancien etat local) et avant tout ce qui
    // lit l'heure, pour que la suite du demarrage travaille deja en UTC.
    migrerRtcVersUtc();
    // [TLS] L'horloge SYSTEME de l'ESP part a 1970 a chaque demarrage, et seul
    // NTP la reglait. Or mbedTLS verifie les dates de validite d'un certificat
    // avec CETTE horloge-la, pas avec la puce RTC : en 1970, tout certificat
    // parait « pas encore valide » et la synchro des horaires echouerait entre
    // le demarrage et le premier NTP reussi - voire indefiniment derriere un
    // reseau qui bloque NTP. On la seme donc avec l'heure de la puce, qui est
    // sauvegardee par la pile. Depuis la 3.0.43 cette heure est de l'UTC, ce qui
    // est exactement ce qu'attend mbedTLS : plus aucun decalage de fuseau ne
    // s'y glisse. Rien d'autre dans ce firmware ne lit l'horloge systeme -
    // toute la logique de priere passe par localNow().
    {
      const uint32_t t = rtc.now().unixtime();
      if (t > 1700000000UL) {            // posterieur a novembre 2023 : plausible
        struct timeval tv = { .tv_sec = (time_t)t, .tv_usec = 0 };
        settimeofday(&tv, nullptr);
        Serial.printf("Horloge systeme semee depuis la RTC (%lu) pour le TLS\n",
                      (unsigned long)t);
      } else {
        Serial.println("RTC sans heure plausible : TLS impossible jusqu'au premier NTP.");
      }
    }
    Serial.println("RTC ready.");
    DateTime now = localNow();
    char buf[64];
    snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u", now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second());
    Serial.print("Current RTC time: ");
    Serial.println(buf);
    // Broche /INT du RTC et son interruption (necessite le fil /INT cable)
    Serial.printf("Attaching RX8025T /INT on pin %d\n", RTC_INT_PIN);
    pinMode(RTC_INT_PIN, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(RTC_INT_PIN), rtc_isr, FALLING);
  }

  // LED data pin (do not use GPIO1/GPIO3). Configure LEDC timer + channel using driver API.
  ledc_timer_config_t ledc_timer = {
    .speed_mode = LEDC_LOW_SPEED_MODE,
    .duty_resolution = (ledc_timer_bit_t)LEDC_RES,
    .timer_num = LEDC_TIMER_0,
    .freq_hz = LEDC_FREQ,
    .clk_cfg = LEDC_AUTO_CLK
  };
  ledc_timer_config(&ledc_timer);
  ledc_channel_config_t ledc_channel = {
    .gpio_num = LED_DATA_PIN,
    .speed_mode = LEDC_LOW_SPEED_MODE,
    .channel = (ledc_channel_t)LEDC_CHANNEL,
    .intr_type = LEDC_INTR_DISABLE,
    .timer_sel = LEDC_TIMER_0,
    .duty = 0,
    .hpoint = 0
  };
  // Only attach LEDC channel to the GPIO if not using addressable LEDs.
  if (!useAddressableLEDs) {
    ledc_channel_config(&ledc_channel);
  } else {
    Serial.println("Skipping LEDC attach because addressable LEDs are enabled");
  }
  setLedDuty(0);

  // If no geo_key stored, seed with provided HERE API key (user-supplied)
  prefs.begin("adhancfg", true);
  String existingKey = prefs.getString("geo_key", "");
  prefs.end();
  if (existingKey.length() == 0) {
    prefs.begin("adhancfg", false);
    prefs.putString("geo_key", "bGuRaRQN7kTgVCUQhL5He5ffERIa-4rVRfVJ6lEKK0g");
    prefs.end();
    Serial.println("Default HERE geo_key written to prefs");
  }

  // ── Security: generate random OTA password and API token at first boot ──────
  // Charset excludes visually ambiguous characters (0/O, 1/I/l)
  static const char SEC_CHARSET[] = "ABCDEFGHJKMNPQRSTUVWXYZabcdefghjkmnpqrstuvwxyz23456789";
  randomSeed(esp_random());  // hardware RNG
  prefs.begin("adhancfg", true);
  _otaPass = prefs.getString("ota_pass", "");
  _apiToken = prefs.getString("api_token", "");
  prefs.end();
  if (_otaPass.length() == 0) {
    for (int i = 0; i < 12; i++) _otaPass += SEC_CHARSET[random(sizeof(SEC_CHARSET) - 1)];
    prefs.begin("adhancfg", false);
    prefs.putString("ota_pass", _otaPass);
    prefs.end();
    Serial.printf("Generated OTA password: %s (store this!)\n", _otaPass.c_str());
  }
  if (_apiToken.length() == 0) {
    for (int i = 0; i < 16; i++) _apiToken += SEC_CHARSET[random(sizeof(SEC_CHARSET) - 1)];
    prefs.begin("adhancfg", false);
    prefs.putString("api_token", _apiToken);
    prefs.end();
    Serial.printf("Generated API token: %s (store this!)\n", _apiToken.c_str());
  }

  // Initialize addressable strip (native driver) if enabled
  if (useAddressableLEDs) {
    // Initialize Adafruit_NeoPixel library
    leds.begin();
    // send initial black frame to clear strip
    leds.clear();
    leds.show();
    delay(50);
    // send a couple more zero frames to ensure reset
    for (int i = 0; i < 2; i++) {
      stripSetAll(0, 0, 0);
      delay(20);
    }
    Serial.printf("Addressable LED strip (Adafruit_NeoPixel) initialized (%u LEDs) on pin %d\n", (uint32_t)LED_NUM, LED_DATA_PIN);
  }

  // Print stored location if any
  double lat, lon, acc;
  if (loadStoredLocation(lat, lon, acc)) {
    Serial.printf("Loaded stored location: %f, %f (acc=%f)\n", lat, lon, acc);
  } else {
    Serial.println("No stored location yet.");
  }

  journalDemarrage();   // [JOURNAL 3.0.60] avant le rattrapage, qui note apres lui
  // Decoupled alarm scheduling: Always schedule on boot if RTC is present (covers Mawaqit-only setups)
  if (rtcPresent) {
    Serial.println("Scheduling next prayer alarm on startup...");
    scheduleNextPrayerAlarm(11);
    rattraperAdhanInterrompu();   // [RATTRAPAGE 3.0.59]
  }

  // [SECU] ROLLBACK OTA : arrive ici = les peripheriques critiques (audio/SD/I2C/
  // RTC/LED) sont initialises sans crash -> on confirme le firmware "valide" et on
  // annule le rollback. Si un OTA defaillant plante AVANT ce point (comme le boot
  // loop de la 2.1.0), il ne se marque jamais valide et le bootloader revient tout
  // seul a la version precedente au prochain reset (plus besoin de cable USB).
  // Place ici (avant la phase provisioning longue) pour ne pas heurter le WDT
  // bootloader (9s) pendant les 5 min possibles de provisioning BLE.
  if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
    Serial.println("[OTA] firmware confirme valide (rollback annule)");
  }

  // ══════════════════════════════════════════════════════════════════════════
  // BOOT : BLE actif jusqu'à config, bouton, ou 5 min d'inactivité
  // ══════════════════════════════════════════════════════════════════════════
  bool wifiConnected = false;

  // [PROD] Reconnexion rapide : tenter D'ABORD le WiFi memorise (apres reboot ou
  // coupure de courant). Le BLE provisioning n'est qu'un FALLBACK (pas de creds
  // ou connexion echouee) -> fini les 5 min hors ligne a chaque redemarrage.
  // (mark_valid est deja fait plus haut -> le WDT bootloader ne gene pas cette attente.)
  // pairBoot : demande d'appairage via /api/pair (survit au reboot via memoire RTC).
  bool pairBoot = (g_pairBootMagic == PAIR_BOOT_MAGIC);
  g_pairBootMagic = 0;   // one-shot : consomme
  Serial.printf("Boot: pairBoot=%d\n", pairBoot ? 1 : 0);

  prefs.begin("adhancfg", true);
  String bootSSID = prefs.getString("wifi_ssid", "");
  String bootPass = prefs.getString("wifi_pass", "");
  const bool directPerm = prefs.getBool("direct_perm", false);   // [DIRECT] maison sans Wi-Fi
  prefs.end();
  g_directPermanent = directPerm;

  if (bootSSID.length() > 0 && !pairBoot) {
    Serial.printf("Boot: tentative WiFi memorise (SSID=%s)...\n", bootSSID.c_str());
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(bootSSID.c_str(), bootPass.c_str());
    unsigned long t0 = millis();
    while (millis() - t0 < 15000 && WiFi.status() != WL_CONNECTED) delay(300);
    if (WiFi.status() == WL_CONNECTED) {
      wifiConnected = true;
      wifiConnectState = WCS_CONNECTED;
      Serial.printf("\n✓ WiFi memorise connecte ! IP=%s\n", WiFi.localIP().toString().c_str());
    } else {
      Serial.println("\n✗ WiFi memorise indisponible -> BLE provisioning.");
    }
  } else if (pairBoot) {
    // Appairage : on entre en BLE PUR (wifiConnected reste false). PAS de WiFi en
    // fond : sa connexion sur ce lien perturbait la boucle BLE (sortie a ~24s). Le
    // WiFi memorise sera reconnecte APRES la fenetre BLE (voir plus bas).
    Serial.println("Boot: APPAIRAGE demande -> BLE pur (WiFi coupe pendant l'appairage)");
  }

#if ENABLE_BLE
  // [3.0.51] Une box DEJA configuree dont le Wi-Fi ne repond pas au demarrage
  // n'entre plus dans la fenetre BLE bloquante ci-dessous : cinq minutes de
  // rouge clignotant pendant lesquelles aucun adhan ne pouvait partir. Tout le
  // monde y passait apres une coupure de courant (la box internet met 1 a 3 min
  // a revenir, nous n'attendons que 15 s), et une cliente sans Wi-Fi, qui passe
  // par son partage de connexion, la prenait pour une panne. Le BLE tourne
  // desormais en ARRIERE-PLAN, 5 min, sans toucher a la lumiere : l'application
  // peut toujours reassocier la box (nouvelle box internet), et la boucle garde
  // la main. La fenetre bloquante reste pour une box neuve (pas de Wi-Fi
  // memorise, rouge clignotant documente dans la FAQ) et pour l'appairage
  // demande par l'application (pairBoot).
  if (!wifiConnected && !pairBoot && bootSSID.length() > 0 && directPerm) {
    // [DIRECT] Maison sans Wi-Fi : pas de BLE (son Wi-Fi s'ouvre a la fin du
    // demarrage, et les deux ensemble ne tiennent pas en memoire), pas de
    // pilote qui cherche sans fin non plus.
    Serial.println("\n══ Maison sans Wi-Fi : le Wi-Fi de la box va s'ouvrir ══");
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false, false);
  } else if (!wifiConnected && !pairBoot && bootSSID.length() > 0) {
    Serial.println("\n══ Wi-Fi memorise injoignable : service normal, BLE en arriere-plan 5 min ══");
    // Le pilote, en reconnexion automatique, reessaie sans arret quand le reseau
    // manque (NO_AP_FOUND relance begin()) : chaque essai derange l'appairage, et
    // ses salves d'emission font partir le capteur tactile tout seul (voir
    // checkConfigButton). On le calme le temps du BLE ; stopBLEProvisioning() le
    // relance.
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false, false);   // arrete l'essai en cours, garde les identifiants
    startBLEProvisioning(false);
    _bleFond = true;
  } else if (!wifiConnected) {
  Serial.println("\n══ BLE provisioning actif ══");
  Serial.println("   Appui bouton = quitter | 5 min sans connexion = quitter auto");
  startBLEProvisioning();

  // Attendre 300ms que le GPIO se stabilise avant de surveiller le bouton
  delay(300);
  bool btnWasHigh = (digitalRead(CONFIG_BUTTON_PIN) == HIGH);

  // Timeout inactivité : 5 minutes sans qu'aucun client ne se connecte
  const unsigned long BLE_INACTIVITY_TIMEOUT_MS = 5UL * 60UL * 1000UL; // 5 min
  unsigned long bleInactivityTimer = millis();
  bool bleHadClient = false;

  while (true) {
    if (_wdtArmed) esp_task_wdt_reset();   // [SECU] nourrit le WDT si arme (provisioning depuis loop)
    unsigned long now = millis();

    // LED rouge clignotante
    if (useAddressableLEDs) {
      if ((now / 300) % 2 == 0) stripSetAll(200, 0, 0);
      else stripSetAll(0, 0, 0);
    } else {
      if ((now / 300) % 2 == 0) setLedDuty(220);
      else setLedDuty(0);
    }

    // Si credentials BLE reçus → traiter
    if (_bleCredsReady) {
      Serial.println("[BLE] Credentials recues — connexion WiFi en cours...");
      handleBLEProvisioning();
      if (WiFi.status() == WL_CONNECTED) {
        wifiConnected = true;
      }
      break;
    }

    // Suivre la connexion client pour réinitialiser le timer d'inactivité
    if (_bleClientConn && !bleHadClient) {
      bleHadClient = true;
      bleInactivityTimer = now;
      Serial.println("[BLE] Client connecte — timer d'inactivite reinitialise.");
    }
    if (!_bleClientConn && bleHadClient) {
      bleHadClient = false;
      bleInactivityTimer = now;
    }

    // Timeout inactivité : 5 min
    if (now - bleInactivityTimer >= BLE_INACTIVITY_TIMEOUT_MS) {
      Serial.println("[BLE] 5 min d'inactivite — arret automatique du BLE.");
      break;
    }

    // [BANC] Le banc de production prend la main. Une carte neuve n'a pas de
    // Wi-Fi : elle arrive ici et y resterait 5 minutes, sourde au cable qui
    // vient de la flasher. Une commande « t:… » la fait donc sortir tout de
    // suite, et on y repond avant de quitter — le banc n'attend jamais.
    if (Serial.available()) {
      String tcmd = Serial.readStringUntil('\n');
      tcmd.trim();
      if (tcmd.startsWith("t:")) {
        Serial.println("[BLE] Banc de production detecte — sortie immediate.");
        bancCommande(tcmd.substring(2));
        break;
      }
    }

    // Bouton tactile : arrêt manuel (transition HIGH→LOW uniquement, anti-rebond).
    // Desactive pendant un appairage demande (pairBoot) pour ne pas sortir tot sur
    // un faux contact du capteur tactile.
    bool btnNow = (digitalRead(CONFIG_BUTTON_PIN) == HIGH);
    if (!pairBoot && btnWasHigh && !btnNow) {
      delay(80);
      if (digitalRead(CONFIG_BUTTON_PIN) == LOW) {
        Serial.println("[BLE] Bouton appuye — arret manuel du BLE.");
        break;
      }
    }
    btnWasHigh = btnNow;

    delay(100);
  }

  // Arrêter le BLE s'il est encore actif
  if (_bleActive) {
    stopBLEProvisioning();
    delay(100);
  }
  }  // fin du fallback : if (!wifiConnected) { BLE provisioning }

  // Apres la fenetre d'appairage : si on n'a PAS ete configure (timeout/annulation)
  // mais qu'on a des creds memorisees, reconnecter le WiFi pour revenir en ligne.
  if (pairBoot && !wifiConnected && bootSSID.length() > 0) {
    Serial.println("Appairage termine sans config -> reconnexion WiFi memorise");
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(bootSSID.c_str(), bootPass.c_str());
    unsigned long t0 = millis();
    while (millis() - t0 < 15000 && WiFi.status() != WL_CONNECTED) delay(300);
    if (WiFi.status() == WL_CONNECTED) {
      wifiConnected = true;
      wifiConnectState = WCS_CONNECTED;
      Serial.printf("Reconnecte apres appairage. IP=%s\n", WiFi.localIP().toString().c_str());
    }
  }
#endif

  // ── Fonctionnement normal : connexion WiFi ou hors-ligne ──
  prefs.begin("adhancfg", true);
  String savedSSID = prefs.getString("wifi_ssid", "");
  String savedPass = prefs.getString("wifi_pass", "");
  prefs.end();

  // Ne tenter le WiFi que si pas déjà connecté via BLE provisioning
  if (WiFi.status() == WL_CONNECTED) {
    wifiConnected = true;
    Serial.printf("WiFi deja connecte — IP=%s\n", WiFi.localIP().toString().c_str());
  } else if (savedSSID.length() > 0 && !_bleFond && !directPerm) {
    Serial.printf("Tentative WiFi: SSID=%s\n", savedSSID.c_str());
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(savedSSID.c_str(), savedPass.c_str());

    unsigned long start = millis();
    while (millis() - start < 15000) {
      if (WiFi.status() == WL_CONNECTED) break;
      delay(500);
      if (_wdtArmed) esp_task_wdt_reset();   // [FIX WDT] delay() ne nourrit pas le WDT
      Serial.print(".");
    }
    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("\n✓ WiFi connecte! IP=%s\n", WiFi.localIP().toString().c_str());
      wifiConnected = true;
      wifiConnectState = WCS_CONNECTED;
      Serial.println("Synchro NTP au boot...");
      if (syncTimeFromNtp(15000)) Serial.println("NTP OK.");
      else Serial.println("NTP echoue.");
      if (rtcPresent) scheduleNextPrayerAlarm(11);
    } else {
      Serial.println("\n✗ WiFi echoue.");
    }
  } else if (directPerm) {
    Serial.println("Maison sans Wi-Fi — hors ligne, le telephone passera par le Wi-Fi de la box.");
  } else if (_bleFond) {
    Serial.println("Wi-Fi memorise injoignable — hors ligne, nouvel essai toutes les 60 s apres le BLE.");
  } else {
    Serial.println("Aucun WiFi sauvegarde — mode hors-ligne.");
  }

  if (wifiConnected) {
    startServices();
  } else {
    Serial.println("Mode hors-ligne — horaires locaux (calcul/RTC) actifs.");
  }
  if (directPerm) demarrerDirect("maison sans Wi-Fi (reglage permanent)", false, false);
#if MESURE_TACTILE
  mtDemarrer();     // [MESURE] la broche du bouton passe en mesure tactile
#endif

  Serial.println("Commandes serie: startap, stopap, startble, stopble, showloc");
}


// ───────────────────── Banc de production (USB) ─────────────────────
// Une carte neuve n'a pas d'identifiants Wi-Fi : au demarrage elle part en
// appairage BLE et reste injoignable par le reseau. La tester imposerait donc
// d'ouvrir un point d'acces et de basculer le Mac dessus a chaque carte. Le
// cable qui vient de servir au flash suffit.
//
// Chaque reponse tient sur UNE ligne prefixee <BANC> : le banc la retrouve
// ainsi au milieu des traces de demarrage, sans avoir a les filtrer.
//
// Ces commandes ne passent PAS par requireApiKey : etre au bout du cable EST
// la preuve d'acces physique. Elles n'ouvrent donc rien sur le reseau.
// ── Remise a zero usine ─────────────────────────────────────────────────────
// Partage entre le cable (t:usine) et le reseau (/api/factory_reset) : une
// seule sequence d'effacement, pour qu'il n'existe pas deux "usine" qui
// divergent. Voir la doc du banc, section « Remise a zero usine ».
static void usineEtatJson(char *buf, size_t n) {
  wifi_config_t wc;
  bool wifiInit = (esp_wifi_get_config(WIFI_IF_STA, &wc) == ESP_OK);
  String savedSsid = wifiInit ? String((const char *)wc.sta.ssid) : String("");
  prefs.begin("adhancfg", true);
  String mq  = prefs.getString("mq_uuid", "");
  String lat = prefs.getString("lat", "");
  bool hasTok = prefs.getString("api_token", "").length() > 0;
  prefs.end();
  snprintf(buf, n,
           "{\"wifi_init\":%s,\"saved_ssid\":\"%s\",\"mq_uuid\":\"%s\",\"lat\":\"%s\",\"api_token\":%s,\"device_id\":\"%s\"}",
           wifiInit ? "true" : "false", savedSsid.c_str(), mq.c_str(), lat.c_str(),
           hasTok ? "true" : "false", deviceIdHex().c_str());
}

// Efface tout ce qui distingue cette carte d'une carte neuve, et rend le
// compte rendu JSON. Ne redemarre PAS : l'appelant repond d'abord, puis reboot.
static void usineEffacer(char *buf, size_t n) {
  stopPlay();
#if ENABLE_BLE
  if (_bleActive) stopBLEProvisioning();
#endif
  // 1. Identifiants Wi-Fi : par l'API du pilote, qui sait ou il les range.
  WiFi.disconnect(true, true);      // wifioff + eraseap
  delay(100);
  WiFi.mode(WIFI_OFF);              // le pilote ne les reecrira pas en s'arretant
  // 2. Nos espaces de noms, explicitement.
  prefs.begin("adhancfg", false); prefs.clear(); prefs.end();
  prefs.begin("v2cfg", false);    prefs.clear(); prefs.end();
  prefs.begin("rituels", false);  prefs.clear(); prefs.end();   // [RITUELS] depuis 3.0.49
  // 3. Coup de balai sur toute la NVS : ce que le pilote Wi-Fi, le BLE ou une
  //    future version y auraient laisse. Le jeton d'API et le mot de passe OTA
  //    sont regeneres au prochain demarrage (voir setup()).
  esp_err_t e1 = nvs_flash_deinit();
  esp_err_t e2 = nvs_flash_erase();
  esp_err_t e3 = nvs_flash_init();
  g_pairBootMagic = 0;              // pas de "reboot en appairage" fantome
  snprintf(buf, n,
           "{\"ok\":%s,\"nvs\":{\"deinit\":%d,\"erase\":%d,\"init\":%d},\"reboot\":true}",
           (e2 == ESP_OK) ? "true" : "false", (int)e1, (int)e2, (int)e3);
}

// GET /api/factory_status — jeton requis. Lu par le banc AVANT la remise a
// zero par le reseau (apres, la carte n'est plus sur le reseau : c'est
// precisement la preuve).
void handleFactoryStatus() {
  if (!requireApiKey()) return;
  char buf[320];
  usineEtatJson(buf, sizeof(buf));
  server.send(200, "application/json", buf);
}

// POST /api/factory_reset {"confirm":"<device_id>"} — jeton requis ET
// l'identifiant de LA carte en confirmation : un appel egare, ou vise sur la
// mauvaise adresse, ne peut pas effacer une carte par erreur. Le boitier
// ferme n'a plus de cable accessible ; c'est cette route que le banc utilise
// pour une carte deja montee et appairee sur le Wi-Fi de l'atelier.
void handleFactoryReset() {
  if (!requireApiKey()) return;
  if (server.method() != HTTP_POST) {
    server.send(405, "text/plain", "Method not allowed");
    return;
  }
  String body = getRequestBody();
  String confirm;
  int k = body.indexOf("\"confirm\"");
  if (k >= 0) {
    int q1 = body.indexOf('"', body.indexOf(':', k) + 1);
    int q2 = (q1 >= 0) ? body.indexOf('"', q1 + 1) : -1;
    if (q1 >= 0 && q2 > q1) confirm = body.substring(q1 + 1, q2);
  }
  if (confirm != deviceIdHex()) {
    server.send(400, "application/json",
                "{\"error\":\"confirm doit etre l'identifiant de cette carte\"}");
    return;
  }
  char buf[160];
  usineEffacer(buf, sizeof(buf));
  server.send(200, "application/json", buf);
  server.client().flush();          // la reponse doit partir AVANT le reboot
  Serial.printf("[USINE] remise a zero par le reseau depuis %s -> %s\n",
                server.client().remoteIP().toString().c_str(), buf);
  delay(400);
  ESP.restart();
}

static void bancRep(const String &json) {
  // UNE SEULE ecriture, marqueur et fin de ligne compris. Entre deux appels a
  // Serial, une tache ESP-IDF (Wi-Fi, NVS) peut glisser sa propre ligne de
  // journal : elle se retrouve alors COLLEE derriere le JSON, avant le saut de
  // ligne, et le banc lit deux choses sur une seule ligne (« Extra data »).
  // C'est arrive sur t:usine, dont la reponse part juste apres l'arret du
  // Wi-Fi et l'effacement de la NVS, au pire moment donc.
  Serial.print(String(F("<BANC>")) + json + F("\r\n"));
  // SURTOUT PAS de Serial.flush() ici. Le delai d'attente du port USB est a
  // zero (voir setup) ; dans ce pilote, flush() avec un delai nul ne peut pas
  // attendre, conclut « USB debranche » et JETTE tout ce qui reste a emettre.
  // La 3.0.14 l'avait ajoute : toutes les reponses etaient coupees a 64 octets,
  // la taille du FIFO materiel. Avec un tampon de 2 Ko (setup), la reponse est
  // mise en file d'un coup et l'interruption la vide toute seule.
}

static void bancCommande(String c) {
  c.trim();
  int esp = c.indexOf(' ');
  String verbe = (esp < 0) ? c : c.substring(0, esp);
  String arg   = (esp < 0) ? String("") : c.substring(esp + 1);
  arg.trim();
  char buf[960];

  if (verbe == "info") {
    snprintf(buf, sizeof(buf),
             "{\"version\":\"3.0.63\",\"hardware\":\"v3\",\"device_id\":\"%s\"}",
             deviceIdHex().c_str());
    bancRep(buf);

#if MESURE_TACTILE
  } else if (verbe == "tactile") {
    // [MESURE] La derniere seconde de mesures (200) : moyenne, mini, maxi.
    const uint32_t seq = mt_seq, n = seq < 200 ? seq : 200;
    uint32_t mini = UINT32_MAX, maxi = 0;
    uint64_t somme = 0;
    for (uint32_t i = seq - n; i < seq; i++) {
      const uint32_t v = mt_tampon ? mt_tampon[i % MT_TAMPON] : 0;
      somme += v;
      if (v < mini) mini = v;
      if (v > maxi) maxi = v;
    }
    snprintf(buf, sizeof(buf),
             "{\"pret\":%s,\"seq\":%lu,\"brut\":%lu,\"lisse\":%lu,\"base\":%lu,\"n\":%lu,\"moy\":%lu,\"min\":%lu,\"max\":%lu}",
             mt_pret ? "true" : "false", (unsigned long)seq, (unsigned long)mt_brut, (unsigned long)mt_lisse,
             (unsigned long)mt_base, (unsigned long)n, (unsigned long)(n ? somme / n : 0),
             (unsigned long)(n ? mini : 0), (unsigned long)maxi);
    bancRep(buf);
#endif

  } else if (verbe == "diag") {
    const Coupure coupureAvant = g_coupure;
    stopPlay("diagnostic");                      // mesure au repos, comme /api/diag
    g_coupure = coupureAvant;
    int kBs = audio.sdBenchKBs("/quran/afs/001.mp3", 256 * 1024);
    snprintf(buf, sizeof(buf),
             "{\"sd_clock_hz\":%lu,\"sd_read_kBs\":%d,\"need_kBs\":16,"
             "\"lecture_max_ms\":%lu,\"gels\":%lu,\"wifi_veille\":\"%s\","
             "\"gel_cpu_max_ms\":%lu,\"dma_ms\":%lu,\"dma_libre\":%lu,\"redemarrage\":\"%s\","
             "\"avant_plantage\":\"%s\",\"avant_plantage_info\":%lu,"
             "\"coupure\":\"%s\",\"coupure_fichier\":\"%s\",\"coupure_apres_ms\":%lu,\"coupure_pct\":%u,\"coupure_bouton_ms\":%lu,"
             "\"btn_actions\":%lu,\"btn_ignores\":%lu,\"btn_max_ms\":%lu,\"btn_niveau\":%d,"
             "\"bouton_actif\":%d,"
             "\"audio_tours\":%lu,\"audio_ecart_max_ms\":%lu,\"audio_sup_dma\":%lu,"
             "\"audio_n50_90\":%lu,\"audio_n90_200\":%lu,\"audio_n200_500\":%lu,\"audio_n500\":%lu,"
             "\"audio_pump_max_ms\":%lu,\"audio_tick_max_ms\":%lu,\"audio_http_max_ms\":%lu,"
             "\"audio_http_uri\":\"%s\","
             "\"free_heap\":%u,\"psram_size\":%u}",
             (unsigned long)audio.sdClock(), kBs,
             (unsigned long)audio.benchMaxMs(), (unsigned long)audio.benchStalls(),
             wifiPsNom(),
             (unsigned long)audio.benchCpuMaxMs(), (unsigned long)g_blocage.dmaMs,
             (unsigned long)g_blocage.dmaLibre, raisonRedemarrage(),
             g_mietteAvant[0] ? g_mietteAvant : "-", (unsigned long)g_mietteAvantInfo,
             g_coupure.cause, g_coupure.fichier, (unsigned long)g_coupure.apresMs, (unsigned)g_coupure.positionPct, (unsigned long)g_coupure.boutonMs,
             (unsigned long)g_btnActions, (unsigned long)g_btnIgnores, (unsigned long)g_btnMaxMs, digitalRead(CONFIG_BUTTON_PIN),
             boutonActif ? 1 : 0,
             (unsigned long)g_blocage.tours, (unsigned long)(g_blocage.ecartMaxUs / 1000),
             (unsigned long)g_blocage.supDma,
             (unsigned long)g_blocage.n50_90, (unsigned long)g_blocage.n90_200,
             (unsigned long)g_blocage.n200_500, (unsigned long)g_blocage.n500,
             (unsigned long)(g_blocage.pumpMaxUs / 1000), (unsigned long)(g_blocage.tickMaxUs / 1000),
             (unsigned long)(g_blocage.httpMaxUs / 1000), g_blocage.httpUri,
             (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getPsramSize());
    bancRep(buf);

  } else if (verbe == "file") {
    bool ex = audio.sdOk() && SD.exists(arg);
    uint32_t sz = 0;
    if (ex) { File f = SD.open(arg); if (f) { sz = f.size(); f.close(); } }
    snprintf(buf, sizeof(buf), "{\"exists\":%s,\"size\":%lu}",
             ex ? "true" : "false", (unsigned long)sz);
    bancRep(buf);

  } else if (verbe == "ls") {
    // Non recursif : le banc interroge un dossier a la fois, ce qui evite de
    // construire une chaine de 456 entrees en RAM.
    String out = "[";
    File dir = SD.open(arg.length() ? arg : "/");
    if (dir) {
      bool premier = true;
      for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
        if (!f.isDirectory()) {
          if (!premier) out += ",";
          out += "\"" + String(f.name()) + "\"";
          premier = false;
        }
        f.close();
      }
      dir.close();
    }
    out += "]";
    bancRep(out);

  } else if (verbe == "rm") {
    // Suppression VOLONTAIREMENT limitee aux jumeaux AppleDouble. Le banc
    // n'a jamais besoin d'effacer autre chose, et cette commande est exposee
    // sur le cable : la restreindre ici, au plus pres du disque, rend
    // impossible d'effacer une recitation par erreur de code ou de frappe.
    int barre = arg.lastIndexOf('/');
    String nom = (barre < 0) ? arg : arg.substring(barre + 1);
    if (!nom.startsWith("._")) {
      bancRep(F("{\"error\":\"refuse : seuls les jumeaux ._ sont supprimables\"}"));
      return;
    }
    bool fait = SD.exists(arg) && SD.remove(arg);
    snprintf(buf, sizeof(buf), "{\"supprime\":%s}", fait ? "true" : "false");
    bancRep(buf);

  } else if (verbe == "play") {
    // Rend aussi la taille : le controle « contenu audio » l'affiche, et le
    // rapport doit dire la meme chose par le cable et par le reseau.
    // « exists » doit dire si le fichier EST LA, pas s'il est utilisable :
    // un fichier de zero octet existe. Les confondre ferait annoncer
    // « absent » pour une copie tronquee — et chercher au mauvais endroit.
    bool present = SD.exists(arg);
    uint32_t sz = 0;
    if (present) { File f = SD.open(arg); if (f) { sz = f.size(); f.close(); } }
    bool ok = audio.playPath(arg.c_str());
    if (ok) isPlaying = true;
    snprintf(buf, sizeof(buf), "{\"started\":%s,\"size\":%lu,\"exists\":%s}",
             ok ? "true" : "false", (unsigned long)sz,
             present ? "true" : "false");
    bancRep(buf);

  } else if (verbe == "track") {
    playTrack(arg.toInt());
    bancRep(F("{\"ok\":true}"));

  } else if (verbe == "stop") {
    stopPlay("banc");
    bancRep(F("{\"ok\":true}"));

  } else if (verbe == "vol") {
    audio.volume(constrain(arg.toInt(), 0, 30));
    bancRep(F("{\"ok\":true}"));

  } else if (verbe == "audiostatus") {
    snprintf(buf, sizeof(buf), "{\"playing\":%s}",
             ((isPlaying && audio.isRunning()) || g_enchainement) ? "true" : "false");
    bancRep(buf);

  } else if (verbe == "led") {
    // Memes effets de bord que handleSetLedScenario : sans eux le test
    // passerait pendant que le bandeau ne bouge pas.
    int sc = arg.toInt();
    if (sc < 0 || sc >= TOTAL_SCENES) { bancRep(F("{\"error\":\"scenario\"}")); return; }
    ledScenario = sc;
    ledCustomActive = false;
    if (ledScenario == 0) {
      setLedDuty(0);
      if (useAddressableLEDs) stripSetAll(0, 0, 0);
    } else {
      setLedDuty(128);
    }
    bancRep(F("{\"ok\":true}"));

  } else if (verbe == "rgb") {
    int r = 0, g = 0, b = 0;
    if (sscanf(arg.c_str(), "%d %d %d", &r, &g, &b) != 3) {
      bancRep(F("{\"error\":\"rgb\"}")); return;
    }
    ledCustomR = (uint8_t)constrain(r, 0, 255);
    ledCustomG = (uint8_t)constrain(g, 0, 255);
    ledCustomB = (uint8_t)constrain(b, 0, 255);
    ledCustomActive = true;
    bancRep(F("{\"ok\":true}"));

  } else if (verbe == "bright") {
    ledBrightness = constrain(arg.toInt(), 0, 100);
    bancRep(F("{\"ok\":true}"));

  } else if (verbe == "ledstatus") {
    snprintf(buf, sizeof(buf),
             "{\"scenario\":%d,\"brightness\":%d,\"custom\":%s}",
             ledScenario, ledBrightness, ledCustomActive ? "true" : "false");
    bancRep(buf);

  } else if (verbe == "rtc") {
    if (rtc.begin()) {
      DateTime now = localNow();
      snprintf(buf, sizeof(buf), "{\"time\":\"%04u-%02u-%02u %02u:%02u:%02u\"}",
               now.year(), now.month(), now.day(),
               now.hour(), now.minute(), now.second());
      bancRep(buf);
    } else {
      bancRep(F("{\"error\":\"RTC absente\"}"));
    }

  } else if (verbe == "wifiscan") {
    // Une carte neuve n'a pas d'identifiants : on ne peut pas la juger sur sa
    // connexion. Compter les reseaux visibles prouve en revanche que la radio
    // et l'antenne fonctionnent — c'est ce qui attrape une soudure ratee.
    int n = WiFi.scanNetworks();
    snprintf(buf, sizeof(buf), "{\"reseaux\":%d}", n);
    bancRep(buf);
    WiFi.scanDelete();

  } else if (verbe == "wifi") {
    snprintf(buf, sizeof(buf), "{\"status\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\"}",
             (WiFi.status() == WL_CONNECTED) ? "connected" : "offline",
             WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
    bancRep(buf);

  } else if (verbe == "usinestatus") {
    // Ce qu'un client remarquerait si la carte partait telle quelle. Le banc
    // le lit AVANT et APRES la remise a zero : le resultat est une mesure.
    char big[320];
    usineEtatJson(big, sizeof(big));
    bancRep(big);

  } else if (verbe == "usine") {
    // Remise a zero usine par le cable : etre au bout du cable EST la preuve
    // d'acces physique, aucune confirmation supplementaire.
    usineEffacer(buf, sizeof(buf));
    bancRep(buf);
    delay(300);                       // le temps que la reponse parte (pas de flush : voir bancRep)
    ESP.restart();

  } else {
    bancRep(F("{\"error\":\"commande inconnue\"}"));
  }
}


void loop() {
  // [SECU] Abonne la tache loop() au watchdog a la 1re iteration seulement, puis
  // la nourrit a chaque tour. Ainsi setup() ne peut pas declencher le WDT.
  if (!_wdtArmed) { esp_task_wdt_add(NULL); _wdtArmed = true; }
  esp_task_wdt_reset();

  // [CREPITEMENT] chronometrage du tour de boucle, pendant la lecture et passe
  // les 3 premieres secondes (voir BlocageAudio)
  // [POMPE 3.0.55] La pompe audio a sa propre tache (I2SAudio::demarrerPompe) :
  // loop() ne l'appelle plus, les ecarts entre pompages se mesurent la-bas.
  const bool _joue = audio.isRunning() && g_blocage.actif();
  // [HEURE] NTP automatique : 5 min apres un echec, 24 h apres un succes. Jamais
  // pendant une lecture (l'attente bloque loop() jusqu'a 8 s), ni pendant la
  // synchro de contenu, qui tient deja la memoire TLS.
  if ((long)(millis() - _ntpProchain) >= 0 && WiFi.status() == WL_CONNECTED
      && !audio.isRunning() && !_syncRunning) {
    _ntpProchain = millis() + 5UL * 60UL * 1000UL;
    if (syncTimeFromNtp(8000) && rtcPresent) scheduleNextPrayerAlarm(2);
  }
  const uint32_t _t1 = micros();
  v2Tick();          // [V2] azkar/coran + sync contenu
  if (_joue) _plusHaut(g_blocage.tickMaxUs, micros() - _t1);

  // [V2] Le modem-sleep WiFi reveille le modem par intervalles et GELE le CPU
  // pendant ce temps -> le decodeur ne remplit plus le DMA I2S -> crepitement.
  //
  // ATTENTION, LE PIEGE : esp_wifi_set_ps() est REMIS A SA VALEUR PAR DEFAUT
  // (WIFI_PS_MIN_MODEM) par chaque appel a WiFi.mode(). Ce fichier en compte
  // onze : appairage BLE, point d'acces, reconnexions, remise a zero usine.
  // La version precedente ne desactivait la veille QU'UNE SEULE FOIS, avec un
  // verrou statique : le boitier demarrait propre, puis la premiere
  // reconnexion reactivait la veille en silence et le verrou interdisait de la
  // recorriger. Mesure au banc sur le meme boitier, meme carte SD :
  //   carte fraichement flashee, jamais reconnectee : 118 ko/s, son propre ;
  //   apres une reconnexion                        :  85 ko/s, crepitement.
  // 85/118 = ~30 % de temps CPU perdu, pas du debit disque perdu.
  //
  // On RE-VERIFIE donc l'etat une fois par seconde et on le corrige des qu'il
  // derive, au lieu de faire confiance a un reglage pose une fois pour toutes.
  static unsigned long _wifiSleepCheck = 0;
  if (millis() - _wifiSleepCheck >= 1000) {
    _wifiSleepCheck = millis();
    // ATTENTION : WiFi.getSleep() ne lit PAS le pilote, il renvoie la variable
    // _sleepEnabled que WiFi.setSleep() vient d'ecrire. L'interroger revient a
    // se demander a soi-meme ce qu'on a decide : la reponse est toujours
    // « pas de veille », meme si le pilote, lui, l'a reactivee. Il faut donc
    // demander l'etat REEL au pilote avec esp_wifi_get_ps().
    wifi_ps_type_t ps = WIFI_PS_NONE;
    if (WiFi.status() == WL_CONNECTED && esp_wifi_get_ps(&ps) == ESP_OK
        && ps != WIFI_PS_NONE) {
      esp_wifi_set_ps(WIFI_PS_NONE);
      WiFi.setSleep(false);
      Serial.println("[WiFi] modem-sleep remis par le pilote -> redesactive");
    }
  }
#if ENABLE_BLE
  // Handle BLE provisioning credentials (received in BLE task, processed here)
  if (_bleActive) {
    handleBLEProvisioning();

    // Auto-stop BLE provisioning in loop after inactivity timeout (if triggered manually)
    static bool loopBleHadClient = false;
    static unsigned long loopBleInactivityTimer = 0;
    static bool lastBleState = false;

    if (_bleActive && !lastBleState) {
      loopBleInactivityTimer = millis();
      loopBleHadClient = _bleClientConn;
    }
    lastBleState = _bleActive;

    if (_bleClientConn && !loopBleHadClient) {
      loopBleHadClient = true;
      loopBleInactivityTimer = millis();
      Serial.println("[BLE] Client connecté (loop) — timer d'inactivité réinitialisé.");
    }
    if (!_bleClientConn && loopBleHadClient) {
      loopBleHadClient = false;
      loopBleInactivityTimer = millis();
    }

    if (millis() - loopBleInactivityTimer >= 5UL * 60UL * 1000UL) {
      Serial.println("[BLE] 5 min d'inactivité (loop) — arrêt automatique du BLE.");
      stopBLEProvisioning();
    }
  }
#endif

  // If you have a config button connected, you can re-enable checkConfigButton();
  checkConfigButton();
  bruitTick();      // [BRUIT BLANC] reprise apres l'adhan
  ledFlushSave();   // [V2] sauvegarde differee de la couleur libre (anti-flash)
  directTick();     // [DIRECT] referme le Wi-Fi de la box quand plus personne ne s'en sert
#if MESURE_TACTILE
  mtTick();         // [MESURE] fin des phases de mesure
#endif

  // Simple serial command interface for testing without a button
  if (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    if (cmd.startsWith("t:")) {
      bancCommande(cmd.substring(2));
    } else if (cmd.equalsIgnoreCase("startap")) {
      startConfigAP();
      Serial.println("AP started via serial command");
#if ENABLE_BLE
    } else if (cmd.equalsIgnoreCase("startble")) {
      if (!_bleActive) {
        startBLEProvisioning();
        Serial.println("BLE provisioning started via serial command");
      } else {
        Serial.println("BLE already active");
      }
    } else if (cmd.equalsIgnoreCase("stopble")) {
      stopBLEProvisioning();
      Serial.println("BLE provisioning stopped via serial command");
#endif
    } else if (cmd.equalsIgnoreCase("direct")) {
      demarrerDirect("commande serie");
      Serial.printf("[DIRECT] %s / %s\n", directSsid().c_str(), g_directActif ? "ouvert" : "refuse");
    } else if (cmd.equalsIgnoreCase("stopdirect")) {
      arreterDirect("commande serie");
    } else if (cmd.equalsIgnoreCase("stopap")) {
      stopConfigAP();
      Serial.println("AP stopped via serial command");
    } else if (cmd.equalsIgnoreCase("showloc")) {
      double lt, ln, ac;
      if (loadStoredLocation(lt, ln, ac)) {
        Serial.printf("Stored location: %f, %f (acc=%f)\n", lt, ln, ac);
      } else {
        Serial.println("No stored location saved yet.");
      }
    } else if (cmd.equalsIgnoreCase("showtime")) {
      if (rtc.begin()) {
        DateTime now = localNow();
        char buf[64];
        snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u", now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second());
        Serial.print("RTC: ");
        Serial.println(buf);
      } else {
        Serial.println("RTC not initialized or not present.");
      }
    } else if (cmd.equalsIgnoreCase("setrtc")) {

      // set RTC to compile time
      if (rtc.begin()) {
        rtc.adjust(heureUtc(DateTime(F(__DATE__), F(__TIME__))));   // compilation = heure locale
        Serial.println("RTC regle sur l'heure de compilation, convertie en UTC.");
        scheduleNextPrayerAlarm(16);
      } else {
        Serial.println("RTC not initialized or not present.");
      }
    } else if (cmd.equalsIgnoreCase("showtimes")) {
      if (rtc.begin()) {
        DateTime now = localNow();
        computeAndPrintPrayerTimes(now);
      } else {
        // if RTC not available, use compile date as fallback
        Serial.println("RTC not present, using compile date for times (approx).");
        DateTime fallback(F(__DATE__), F(__TIME__));
        computeAndPrintPrayerTimes(fallback);
      }

    } else if (cmd.equalsIgnoreCase("setalarmtest")) {
      // set an alarm for the next minute (test)
      if (rtc.begin()) {
        DateTime now = localNow();
        int mm = (now.minute() + 1) % 60;
        int hh = now.hour() + (now.minute() == 59 ? 1 : 0);
        scheduledPrayerIndex = 1;  // test play track 1
        g_alarmeTest = true;
        scheduledPrayerTime = DateTime(now.year(), now.month(), now.day(), hh % 24, mm, 0);
        { DateTime _u = heureUtc(scheduledPrayerTime); rtcSetAlarmDaily(_u.hour(), _u.minute()); }
        Serial.printf("Test alarm set for %02d:%02d\n", hh % 24, mm);
      } else {
        Serial.println("RTC not present; cannot set alarm.");
      }
    } else if (cmd.equalsIgnoreCase("cancelalarms")) {
      rtcDisableAlarms();
      Serial.println("Alarmes RTC desactivees et effacees.");
    } else if (cmd.equalsIgnoreCase("shownextalarm")) {
      if (scheduledPrayerIndex > 0) {
        Serial.printf("Next scheduled prayer %d at %04u-%02u-%02u %02d:%02d\n", scheduledPrayerIndex, scheduledPrayerTime.year(), scheduledPrayerTime.month(), scheduledPrayerTime.day(), scheduledPrayerTime.hour(), scheduledPrayerTime.minute());
      } else {
        Serial.println("No prayer alarm scheduled.");
      }
    } else if (cmd.equalsIgnoreCase("sdreinit")) {
      if (tryReinitSD(3)) {
        Serial.println("[SD] Reinit OK via commande serie");
      } else {
        Serial.println("[SD] Reinit echouee");
      }
    } else if (cmd.startsWith("forcetrack1")) {
      // formats: forcetrack1 on | forcetrack1 off | forcetrack1 status
      String arg = cmd.substring(11);
      arg.trim();
      if (arg.equalsIgnoreCase("on")) {
        prefs.begin("adhancfg", false);
        prefs.putBool("force_t1", true);
        prefs.end();
        forcePlayTrack1 = true;
        Serial.println("forcePlayTrack1 set: ON (persisted)");
      } else if (arg.equalsIgnoreCase("off")) {
        prefs.begin("adhancfg", false);
        prefs.putBool("force_t1", false);
        prefs.end();
        forcePlayTrack1 = false;
        Serial.println("forcePlayTrack1 set: OFF (persisted)");
      } else if (arg.equalsIgnoreCase("status") || arg.length() == 0) {
        Serial.printf("forcePlayTrack1 is %s\n", forcePlayTrack1 ? "ON" : "OFF");
      } else {
        Serial.println("Usage: forcetrack1 on|off|status");
      }
    } else {
      Serial.printf("Unknown command: %s\n", cmd.c_str());
    }
    // playback commands
    if (cmd.startsWith("play ")) {
      int t = cmd.substring(5).toInt();
      playTrack(t);
    } else if (cmd.equalsIgnoreCase("stopplay")) {
      stopPlay("console serie");
    }
  }
  // Detection de fin de lecture (la pompe I2S est dans sa tache)
  if (isPlaying && !audio.isRunning()) {
    onPlaybackFinished();
  }
  // Update LED pattern according to scenario
  static unsigned long lastLedTick = 0;
  static int blinkState = 0;
  unsigned long now = millis();
  // if an LED test is active and expired, restore previous scenario
  if (ledTestUntil != 0 && millis() > ledTestUntil) {
    ledTestUntil = 0;
    ledScenario = (prevLedScenario >= 0) ? prevLedScenario : 0;
    prevLedScenario = -1;
  }
  // run LED updates at 50Hz max
  if (now - lastLedTick >= 20) {
    lastLedTick = now;
    if (useAddressableLEDs) {
      // addressable animations
      static uint32_t lastPhase = 0;
      uint32_t phase = (now / 20) % 1000;
      if (g_razVert) {
        // [RAZ] Rouge et vert en alternance (choix d'Adel) : le vert seul se lisait
        // « c'est bon ». Intensite fixe, visible meme si le client a regle la lumiere
        // tres bas. ledScenario n'est pas touche : la scene revient seule.
        const bool rouge = (now / 400) % 2 == 0;
        for (uint16_t i = 0; i < LED_NUM; i++) leds.setPixelColor(i, rouge ? 170 : 0, rouge ? 0 : 150, 0);
        leds.show();
      // If a LED test is active, run a short moving rainbow/chase
      } else if (ledTestUntil != 0 && millis() <= ledTestUntil) {
        // moving rainbow across the strip using Adafruit_NeoPixel
        uint8_t offset = (now / 10) & 0xFF;
        leds.clear();
        uint16_t activeCount = LED_NUM;
        for (uint16_t i = 0; i < LED_NUM; i++) {
          uint8_t hue = (uint8_t)((i * 256 / activeCount) + offset);
          uint8_t r, g, b;
          hsv2rgb(hue, 255, 220, r, g, b);  // full saturation, slightly reduced brightness
          uint8_t r_adj = (r * ledBrightness) / 100;
          uint8_t g_adj = (g * ledBrightness) / 100;
          uint8_t b_adj = (b * ledBrightness) / 100;
          leds.setPixelColor(i, leds.Color(r_adj, g_adj, b_adj));
        }
        leds.show();
      } else if (ledCustomActive && ledScenario != SCENE_PRAYER) {
        // Couleur RGB libre choisie depuis la roue chromatique. [LED 3.0.60]
        // Sauf pendant la scene de priere : elle passait avant tout, donc une
        // box reglee sur une couleur libre ne changeait jamais de lumiere a
        // l'adhan (Fajr du 22/10/2026 chez Adel). La couleur n'est pas touchee,
        // elle revient d'elle-meme quand stopPlay() restaure le scenario.
        stripSetAll(ledCustomR, ledCustomG, ledCustomB);
      } else {
        // New scene handling: static colors, blink (reserved), dynamic unified scenes
        if (ledScenario >= 0 && ledScenario < NUM_STATIC_COLORS) {
          // static color scene
          uint8_t r = STATIC_COLORS[ledScenario][0];
          uint8_t g = STATIC_COLORS[ledScenario][1];
          uint8_t b = STATIC_COLORS[ledScenario][2];
          stripSetAll(r, g, b);
        } else if (ledScenario == BLINK_INDEX) {
          // blink indication for AP/config mode: solid red, faster
          if ((now / 300) % 2 == 0) {
            // ON: solid red
            stripSetAll(200, 0, 0);
          } else {
            // OFF: ensure fully black frame (no stray channels)
            stripSetAll(0, 0, 0);
          }
        } else if (ledScenario == DYN_HUE_INDEX) {
          // dynamic hue: all LEDs same hue, cycling over time
          uint8_t hue = (now / 20) & 0xFF;  // slow hue sweep
          const uint8_t vMax = 180;
          float breath = 0.8f + 0.2f * sinf((float)now * (2.0f * 3.14159265f / 5000.0f));
          uint8_t v = (uint8_t)constrain((int)(vMax * breath), 0, 255);
          uint8_t r, g, b;
          hsv2rgb(hue, 255, v, r, g, b);
          stripSetAll(r, g, b);
        } else if (ledScenario == DYN_FADE_INDEX) {
          // dynamic fade between static palette colors (all LEDs same color)
          const uint32_t period = 4000;  // ms per transition
          uint32_t t = now % (period * NUM_STATIC_COLORS);
          uint8_t idx = t / period;
          uint8_t next = (idx + 1) % NUM_STATIC_COLORS;
          float ft = (float)(t % period) / (float)period;
          // linear interpolate between STATIC_COLORS[idx] -> [next]
          uint8_t r = (uint8_t)((1.0f - ft) * STATIC_COLORS[idx][0] + ft * STATIC_COLORS[next][0]);
          uint8_t g = (uint8_t)((1.0f - ft) * STATIC_COLORS[idx][1] + ft * STATIC_COLORS[next][1]);
          uint8_t b = (uint8_t)((1.0f - ft) * STATIC_COLORS[idx][2] + ft * STATIC_COLORS[next][2]);
          stripSetAll(r, g, b);
        } else if (ledScenario == SCENE_PRAYER) {
          float breath = 0.5f + 0.5f * sinf((float)now * (2.0f * 3.14159265f / 4000.0f));
          stripSetAll(0, (uint8_t)(150 * breath), (uint8_t)(105 * breath));
        } else if (ledScenario == SCENE_STARS) {
          // Ciel etoile : fond bleu nuit, et des LED qui s'allument une a une
          // en points brillants puis s'eteignent. Contrairement aux autres
          // scenes, rien n'est global : chaque LED a sa propre vie.
          static uint32_t starAt[LED_NUM];      // debut du scintillement
          static uint16_t starDur[LED_NUM];     // duree
          static uint8_t  starPeak[LED_NUM];    // eclat maximal
          static bool starsReady = false;
          if (!starsReady) {
            for (uint16_t i = 0; i < LED_NUM; i++) { starAt[i] = 0; starDur[i] = 0; }
            starsReady = true;
          }

          // Environ 3 nouvelles etoiles par seconde, sur une LED libre.
          if (random(0, 100) < 6) {
            uint16_t i = random(0, LED_NUM);
            if (now - starAt[i] >= starDur[i]) {          // seulement si elle est eteinte
              starAt[i]   = now;
              starDur[i]  = 900 + random(0, 1400);        // 0,9 .. 2,3 s
              starPeak[i] = 150 + random(0, 106);         // eclat variable
            }
          }

          leds.clear();
          for (uint16_t i = 0; i < LED_NUM; i++) {
            // Fond de ciel : bleu nuit tres sombre, jamais tout a fait noir.
            float v = 0.0f;
            if (now - starAt[i] < starDur[i]) {
              float p = (float)(now - starAt[i]) / (float)starDur[i];
              v = 0.5f * (1.0f - cosf(6.2831853f * p));   // montee puis extinction douce
            }
            uint8_t r = (uint8_t)(starPeak[i] * v * 0.80f);
            uint8_t g = (uint8_t)(starPeak[i] * v * 0.88f);
            uint8_t b = (uint8_t)(14.0f + starPeak[i] * v);   // 14 = lueur du ciel
            leds.setPixelColor(i, leds.Color((r * ledBrightness) / 100,
                                             (g * ledBrightness) / 100,
                                             (b * ledBrightness) / 100));
          }
          leds.show();
        } else if (ledScenario == SCENE_CANDLE) {
          // Effet bougie. Une flamme bouge LENTEMENT : si la lumiere saute a
          // chaque image, l'oeil lit une panne et non une bougie. On construit
          // donc un mouvement continu — trois oscillations lentes de periodes
          // non multiples entre elles (le motif ne se repete jamais vraiment)
          // plus une derive tres douce — et on n'ajoute qu'un rare « coup
          // d'air » a enveloppe progressive. La teinte, elle, reste chaude en
          // permanence : seule la luminosite varie.
          static float candleDrift = 0.0f, candleDriftTarget = 0.0f;
          static uint32_t candleDriftAt = 0;
          static float candleFlutter = 0.0f;
          static uint32_t candleFlutterStart = 0, candleFlutterDur = 1, candleFlutterAt = 2500;
          static float candlePhase[LED_NUM];
          static bool candleReady = false;

          if (!candleReady) {
            for (uint16_t i = 0; i < LED_NUM; i++) {
              candlePhase[i] = (float)random(0, 628) / 100.0f;   // 0 .. 2*PI
            }
            candleReady = true;
          }

          float ct = (float)now * 0.001f;   // secondes

          // Derive lente : empeche le motif de se figer, sans etre visible.
          if (now >= candleDriftAt) {
            candleDriftTarget = (float)(random(0, 60) - 30) / 1000.0f;   // +/- 0.03
            candleDriftAt = now + 900 + random(0, 1200);
          }
          candleDrift += (candleDriftTarget - candleDrift) * 0.02f;

          // Coup d'air : toutes les 3 a 7 s, un creux court dont l'entree et la
          // sortie sont adoucies par une demi-cosinusoide (jamais de saut net).
          if (now >= candleFlutterAt) {
            candleFlutter = 0.09f + (float)random(0, 90) / 1000.0f;    // 0.09 .. 0.18
            candleFlutterStart = now;
            candleFlutterDur = 320 + random(0, 220);
            candleFlutterAt = now + 1800 + random(0, 2700);           // 1,8 .. 4,5 s
          }
          float candleDip = 0.0f;
          if (now - candleFlutterStart < candleFlutterDur) {
            float p = (float)(now - candleFlutterStart) / (float)candleFlutterDur;
            candleDip = candleFlutter * 0.5f * (1.0f - cosf(6.2831853f * p));
          }

          float candleBase = 0.87f
                           + 0.055f * sinf(ct * 0.90f)
                           + 0.035f * sinf(ct * 2.30f + 1.7f)
                           + 0.022f * sinf(ct * 5.10f + 3.1f)
                           + candleDrift - candleDip;

          leds.clear();
          for (uint16_t i = 0; i < LED_NUM; i++) {
            // Chaque LED respire avec son propre decalage : la lumiere se
            // deplace doucement dans le boitier, sans scintillement parasite.
            float intensity = candleBase + 0.040f * sinf(ct * 1.40f + candlePhase[i]);
            intensity = constrain(intensity, 0.35f, 1.0f);

            // Teinte orangee profonde, proche du rouge : le vert reste bas
            // (moins d'un tiers du rouge) et le bleu quasi nul. Elle ne
            // s'eclaircit que tres legerement quand la flamme monte.
            float k = (intensity - 0.35f) / 0.65f;
            uint8_t r = 255;
            uint8_t g = (uint8_t)(46.0f + 34.0f * k);
            uint8_t b = (uint8_t)(2.0f + 5.0f * k);

            uint8_t r_adj = (uint8_t)((r * intensity * ledBrightness) / 100);
            uint8_t g_adj = (uint8_t)((g * intensity * ledBrightness) / 100);
            uint8_t b_adj = (uint8_t)((b * intensity * ledBrightness) / 100);

            leds.setPixelColor(i, leds.Color(r_adj, g_adj, b_adj));
          }
          leds.show();
        } else if (ledScenario == SCENE_WAVE) {
          // Vague. Attention : un motif qui se contente de se DEPLACER le long
          // du ruban est invisible ici — le diffuseur melange les 25 LED, et la
          // somme de lumiere reste constante. L'effet doit donc varier dans le
          // TEMPS : la vague enfle lentement puis retombe, du bleu profond vers
          // le turquoise clair, comme une lame qui monte et se brise.
          float wt = (float)now * 0.001f;
          float p = fmodf(wt / 6.0f, 1.0f);                  // cycle de 6 s
          float swell = 0.5f * (1.0f - cosf(6.2831853f * p));
          swell = powf(swell, 1.6f);                         // montee lente, crete franche

          // La crete se deplace aussi le long du ruban : invisible dans un
          // boitier diffusant, mais joli sur un ruban apparent.
          float head = fmodf(wt * 3.2f, (float)LED_NUM);

          uint8_t r = (uint8_t)(10.0f + 50.0f * swell);
          uint8_t g = (uint8_t)(60.0f + 160.0f * swell);
          uint8_t b = (uint8_t)(180.0f + 75.0f * swell);

          leds.clear();
          for (uint16_t i = 0; i < LED_NUM; i++) {
            float d = fabsf((float)i - head);
            if (d > LED_NUM / 2.0f) d = LED_NUM - d;
            float local = 0.78f + 0.22f * expf(-(d * d) / 9.0f);
            float intensity = (0.30f + 0.70f * swell) * local;

            leds.setPixelColor(i, leds.Color(
              (uint8_t)((r * intensity * ledBrightness) / 100),
              (uint8_t)((g * intensity * ledBrightness) / 100),
              (uint8_t)((b * intensity * ledBrightness) / 100)));
          }
          leds.show();
        } else if (ledScenario == SCENE_DAWN) {
          // Aube : traversee tres lente de la nuit vers le jour puis retour.
          // Un cycle complet dure six minutes ; une respiration a peine
          // perceptible evite que l'ensemble paraisse fige.
          static const uint8_t DAWN[][3] = {
            {   6,   8,  46 },   // nuit profonde
            {  46,  22,  78 },   // premiere lueur violette
            { 150,  54,  52 },   // horizon rougeoyant
            { 245, 132,  60 },   // lever du soleil
            { 255, 198, 146 },   // plein jour, chaud
          };
          const uint8_t DAWN_N = 5;
          const float DAWN_PERIOD = 360.0f;                  // secondes aller-retour

          float dt = fmodf((float)now * 0.001f, DAWN_PERIOD) / DAWN_PERIOD;
          float tri = (dt < 0.5f) ? (dt * 2.0f) : (2.0f - dt * 2.0f);   // 0->1->0
          float pos = tri * (DAWN_N - 1);
          uint8_t k = (uint8_t)pos;
          if (k >= DAWN_N - 1) k = DAWN_N - 2;
          float f = pos - k;

          float breathe = 0.94f + 0.06f * sinf((float)now * 0.00042f);
          uint8_t r = (uint8_t)(((1.0f - f) * DAWN[k][0] + f * DAWN[k + 1][0]) * breathe);
          uint8_t g = (uint8_t)(((1.0f - f) * DAWN[k][1] + f * DAWN[k + 1][1]) * breathe);
          uint8_t b = (uint8_t)(((1.0f - f) * DAWN[k][2] + f * DAWN[k + 1][2]) * breathe);
          stripSetAll(r, g, b);
        } else {
          stripSetAll(0, 0, 0);
        }
      }
    } else {
      // single-channel PWM fallback (original behavior)
      // PWM fallback: approximate by setting global brightness from chosen scene
      if (ledScenario >= 0 && ledScenario < NUM_STATIC_COLORS) {
        uint8_t r = STATIC_COLORS[ledScenario][0];
        uint8_t g = STATIC_COLORS[ledScenario][1];
        uint8_t b = STATIC_COLORS[ledScenario][2];
        // convert RGB to perceived brightness (simple average)
        uint16_t bright = ((uint16_t)r + (uint16_t)g + (uint16_t)b) / 3;
        bright = (bright * ledBrightness) / 100;
        // map 0..255 -> 0..(max duty)
        setLedDuty(bright);
      } else if (ledScenario == BLINK_INDEX) {
        if ((now / 300) % 2 == 0) setLedDuty((220 * ledBrightness) / 100);
        else setLedDuty(0);
      } else if (ledScenario == DYN_HUE_INDEX) {
        const uint8_t vMax = 180;
        float breath = 0.8f + 0.2f * sinf((float)now * (2.0f * 3.14159265f / 5000.0f));
        uint8_t v = (uint8_t)constrain((int)(vMax * breath), 0, 255);
        v = (v * ledBrightness) / 100;
        setLedDuty(v);
      } else if (ledScenario == DYN_FADE_INDEX) {
        const uint32_t period = 4000;  // ms per transition
        uint32_t t = now % (period * NUM_STATIC_COLORS);
        uint8_t idx = t / period;
        uint8_t next = (idx + 1) % NUM_STATIC_COLORS;
        float ft = (float)(t % period) / (float)period;
        uint8_t r = (uint8_t)((1.0f - ft) * STATIC_COLORS[idx][0] + ft * STATIC_COLORS[next][0]);
        uint8_t g = (uint8_t)((1.0f - ft) * STATIC_COLORS[idx][1] + ft * STATIC_COLORS[next][1]);
        uint8_t b = (uint8_t)((1.0f - ft) * STATIC_COLORS[idx][2] + ft * STATIC_COLORS[next][2]);
        uint16_t bright = ((uint16_t)r + (uint16_t)g + (uint16_t)b) / 3;
        bright = (bright * ledBrightness) / 100;
        setLedDuty(bright);
      } else if (ledScenario == SCENE_PRAYER || ledScenario == SCENE_STARS || ledScenario == SCENE_WAVE || ledScenario == SCENE_DAWN) {
        float breath = 0.5f + 0.5f * sinf((float)now * (2.0f * 3.14159265f / 4000.0f));
        uint8_t v = (uint8_t)(150 * breath);
        v = (v * ledBrightness) / 100;
        setLedDuty(v);
      } else if (ledScenario == SCENE_CANDLE) {
        // Effet bougie sur un seul canal PWM : meme mouvement lent que la
        // version adressable, sans la variation par LED.
        static float pwmDrift = 0.0f, pwmDriftTarget = 0.0f;
        static uint32_t pwmDriftAt = 0;
        static float pwmFlutter = 0.0f;
        static uint32_t pwmFlutterStart = 0, pwmFlutterDur = 1, pwmFlutterAt = 2500;

        float ct = (float)now * 0.001f;

        if (now >= pwmDriftAt) {
          pwmDriftTarget = (float)(random(0, 60) - 30) / 1000.0f;
          pwmDriftAt = now + 900 + random(0, 1200);
        }
        pwmDrift += (pwmDriftTarget - pwmDrift) * 0.02f;

        if (now >= pwmFlutterAt) {
          pwmFlutter = 0.09f + (float)random(0, 90) / 1000.0f;
          pwmFlutterStart = now;
          pwmFlutterDur = 320 + random(0, 220);
          pwmFlutterAt = now + 1800 + random(0, 2700);
        }
        float pwmDip = 0.0f;
        if (now - pwmFlutterStart < pwmFlutterDur) {
          float p = (float)(now - pwmFlutterStart) / (float)pwmFlutterDur;
          pwmDip = pwmFlutter * 0.5f * (1.0f - cosf(6.2831853f * p));
        }

        float intensity = 0.87f
                        + 0.055f * sinf(ct * 0.90f)
                        + 0.035f * sinf(ct * 2.30f + 1.7f)
                        + 0.022f * sinf(ct * 5.10f + 3.1f)
                        + pwmDrift - pwmDip;
        intensity = constrain(intensity, 0.35f, 1.0f);

        uint8_t v = (uint8_t)(255 * intensity);
        v = (v * ledBrightness) / 100;
        setLedDuty(v);
      } else {
        setLedDuty(0);
      }
    }
  }
  // Handle alarm triggers
  static uint32_t lastPrayerTriggeredUnix = 0;
  uint32_t nowUnix = 0;
  if (rtcPresent) {
    DateTime _ln = localNow();   // compare a scheduledPrayerTime, qui est locale
    if (_ln.month() >= 1 && _ln.month() <= 12 && _ln.year() >= 2020 && _ln.year() <= 2100)
      nowUnix = _ln.unixtime();
  }

  bool shouldTrigger = false;

  if (softwareAlarmAt != 0 && (int32_t)(millis() - softwareAlarmAt) >= 0) {   // [SAUT] tient au debordement de millis()
    Serial.println("Software fallback alarm triggered (millis)");
    shouldTrigger = true;
  }
  if (nowUnix > 0 && scheduledPrayerIndex > 0 && nowUnix >= scheduledPrayerTime.unixtime()) {
    Serial.println("RTC reached scheduled prayer time (fallback polling)");
    shouldTrigger = true;
  }
  if (rtcAlarmFlag && !timeUsable()) {
    // [COUPURES] heure inconnue : alarme ignoree et reprogrammee.
    rtcAlarmFlag = false;
    Serial.println("[COUPURES] Alarme ignoree : heure non fiable (attente NTP).");
    if (scheduledPrayerIndex != 2) journal(J_HEURE, scheduledPrayerIndex);   // [JOURNAL]
    if (rtcPresent) scheduleNextPrayerAlarm(13);
  }
  if (rtcAlarmFlag) {
    Serial.println("Alarme RTC declenchee.");
    shouldTrigger = true;
  }

  if (shouldTrigger) {
    softwareAlarmAt = 0;
    rtcAlarmFlag = false;
    rtcClearAlarmFlags();

    if (nowUnix == 0 || (nowUnix - lastPrayerTriggeredUnix) > 60) {
      lastPrayerTriggeredUnix = nowUnix;
      if (scheduledPrayerIndex > 0) {
        // Read once-per-day trigger info from NVS to protect against duplicate triggers
        prefs.begin("adhancfg", true);
        int lastTrigIdx = prefs.getInt("last_trig_idx", 0);
        int lastTrigDay = prefs.getInt("last_trig_day", 0);
        int lastTrigMon = prefs.getInt("last_trig_mon", 0);
        int lastTrigYr = prefs.getInt("last_trig_yr", 0);
        prefs.end();

        if (lastTrigIdx == scheduledPrayerIndex && lastTrigDay == scheduledPrayerTime.day() && lastTrigMon == scheduledPrayerTime.month() && lastTrigYr == scheduledPrayerTime.year()) {
          Serial.printf("Duplicate adhan protection: Prayer index %d on %04d-%02d-%02d already played. Skipping.\n",
                        scheduledPrayerIndex, scheduledPrayerTime.year(), scheduledPrayerTime.month(), scheduledPrayerTime.day());
          if (scheduledPrayerIndex != 2) journal(J_DOUBLON, scheduledPrayerIndex);   // [JOURNAL]
        } else {
          g_declencheIdx = (uint8_t)scheduledPrayerIndex;   // [SAUT] temoin RAM, avant la NVS
          g_declencheA = scheduledPrayerTime.unixtime();
          // Write trigger info to NVS
          prefs.begin("adhancfg", false);
          prefs.putInt("last_trig_idx", scheduledPrayerIndex);
          prefs.putInt("last_trig_day", scheduledPrayerTime.day());
          prefs.putInt("last_trig_mon", scheduledPrayerTime.month());
          prefs.putInt("last_trig_yr", scheduledPrayerTime.year());
          prefs.end();

          int trackToPlay = 2;  // Default to 2
          bool playDuaaAfter = true;
          if (getPrayerPlaybackForIndex(scheduledPrayerIndex, trackToPlay, playDuaaAfter)) {
            Serial.printf("Prayer index %d\n", scheduledPrayerIndex);

            // Apply specific volume for this prayer
            int prayerVol = 20;
            prefs.begin("adhancfg", true);
            int globalVol = prefs.getInt("volume", 20);
            if (scheduledPrayerIndex == 1) prayerVol = prefs.getInt("ah_fajr_vol", globalVol);
            else if (scheduledPrayerIndex == 3) prayerVol = prefs.getInt("ah_dhuhr_vol", globalVol);
            else if (scheduledPrayerIndex == 4) prayerVol = prefs.getInt("ah_asr_vol", globalVol);
            else if (scheduledPrayerIndex == 5) prayerVol = prefs.getInt("ah_magh_vol", globalVol);
            else if (scheduledPrayerIndex == 6) prayerVol = prefs.getInt("ah_isha_vol", globalVol);
            prefs.end();
            audio.volume(prayerVol);
            Serial.printf("[Audio] Volume temporaire %d pour priere %d\n", prayerVol, scheduledPrayerIndex);

            // Protect against playing duaa as adhan
            if (trackToPlay == 1) trackToPlay = 2;

            // Activate prayer LED scene
            if (prayerPrevLedScenario < 0) {
              prayerPrevLedScenario = ledScenario;
              ledScenario = SCENE_PRAYER;
              Serial.printf("LED switched to PRAYER scene (was %d)\n", prayerPrevLedScenario);
            }

            // [JOURNAL] Avant d'ouvrir le son : si la carte meurt en l'ouvrant,
            // cette ligne reste, avec la RAM qu'il y avait et ce qui tournait.
            journal(J_ALARME, scheduledPrayerIndex, trackToPlay,
                    (_syncRunning ? J_ACT_SYNCHRO : 0) | (_sdTestRunning ? J_ACT_SDTEST : 0) |
                    (audio.isRunning() ? J_ACT_LECTURE : 0));

            // [RATTRAPAGE 3.0.59] Si la carte redemarre pendant le lancement,
            // rattraperAdhanInterrompu() le rejouera au demarrage.
            g_adhanEnCoursIdx = scheduledPrayerIndex;
            g_adhanEnCoursA = scheduledPrayerTime.unixtime();
            g_adhanEnCours = ADHAN_EN_COURS_MAGIC;
            g_ramAudioManque = false;
            int joue;
            if (playDuaaAfter) {
              shouldPlayDuaaAfterAdhan = true;
              Serial.printf("Playing adhan first (track %d), then duaa (track 1)\n", trackToPlay);
              adhanTrackBeforeDuaa = joue = jouerAdhan(trackToPlay, scheduledPrayerIndex == 1);
            } else {
              shouldPlayDuaaAfterAdhan = false;
              adhanTrackBeforeDuaa = 0;
              Serial.printf("Playing adhan directly (track %d) without duaa\n", trackToPlay);
              joue = jouerAdhan(trackToPlay, scheduledPrayerIndex == 1);
            }
            if (!joue && g_ramAudioManque) {
              // [RATTRAPAGE 3.0.59] Pas de RAM pour le canal audio : plutot
              // que le silence, un redemarrage propre (RAM neuve) et l'adhan
              // rejoue aussitot par rattraperAdhanInterrompu().
              Serial.println("[RATTRAPAGE] RAM audio insuffisante : redemarrage pour jouer l'adhan");
              journal(J_RAM, scheduledPrayerIndex, trackToPlay);   // [JOURNAL]
              delay(200);
              ESP.restart();
            }
            g_adhanEnCours = 0;             // lance (ou rien a jouer) : pas de rattrapage
            if (joue) journalDebutAdhan(scheduledPrayerIndex, joue);   // [JOURNAL]
            else journal(J_RIEN, scheduledPrayerIndex, trackToPlay);
            demoPriereA = (uint32_t)nowUnix;   // [MOSQUEE] point de depart du silence d'apres
            mqttPublishPrayerFired(scheduledPrayerIndex);
          } else {
            Serial.printf("Skipping non-adhan event for index %d\n", scheduledPrayerIndex);
            if (scheduledPrayerIndex != 2) journal(J_DESACTIVEE, scheduledPrayerIndex);   // [JOURNAL]
          }
        }
      }
    } else {
      Serial.println("Skipped duplicate alarm trigger within 60s");
    }
    scheduleNextPrayerAlarm(12);
  }

  // Async WiFi connect state machine
  if (wifiConnectState == WCS_CONNECTING) {
    wl_status_t st = WiFi.status();
    if (st == WL_CONNECTED) {
      wifiConnectState = WCS_CONNECTED;
      Serial.printf("✓ WiFi connected: %s (IP: %s)\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
      // Save credentials
      prefs.begin("adhancfg", false);
      prefs.putString("wifi_ssid", wifiConnectSSID);
      prefs.putString("wifi_pass", wifiConnectPass);
      prefs.end();
      // [3.0.51] Services jamais lances (box allumee sans reseau) : le bloc
      // « Wi-Fi revenu » juste en dessous les demarre, mDNS, OTA et MQTT compris.
      // Les relancer ici aussi les initialiserait deux fois.
      if (g_servicesDemarres) {
        // mDNS
        if (MDNS.begin("adhanbox")) {
          MDNS.addService("http", "tcp", 80);
          Serial.println("mDNS: adhanbox.local");
        }
        setupOTA();
      }
      // NTP + prayer reschedule
      if (syncTimeFromNtp(15000) && rtcPresent) scheduleNextPrayerAlarm(3);
      // Init MQTT if broker stored
      if (g_servicesDemarres) {
        prefs.begin("adhancfg", true);
        String broker = prefs.getString("mqtt_broker", "");
        prefs.end();
        if (broker.length() > 0) {
          mqtt.setServer(broker.c_str(), MQTT_PORT);
          mqtt.setCallback(mqttCallback);
        }
      }
    } else if (millis() - wifiConnectStart > WIFI_CONNECT_TIMEOUT_MS) {
      wifiConnectState = WCS_FAILED;
      Serial.println("✗ Async WiFi connect timed out");
      WiFi.disconnect(true);
    }
  }

  // [3.0.51] Le Wi-Fi est la, mais rien ne repond encore a l'application : box
  // allumee sans reseau, reseau revenu depuis (reconnexion du pilote, essai des
  // 60 s, appairage). On lance les services, apres avoir rendu la memoire du BLE
  // d'arriere-plan : le serveur web et la synchro ne tiennent pas a cote.
  if (!g_servicesDemarres && WiFi.status() == WL_CONNECTED) {
#if ENABLE_BLE
    if (_bleActive && _bleFond) {
      Serial.println("[BLE] Wi-Fi revenu : fin du BLE d'arriere-plan.");
      stopBLEProvisioning();
    }
#endif
    if (!_bleActive) {
      Serial.printf("[WiFi] Reseau revenu (IP %s) : demarrage des services.\n",
                    WiFi.localIP().toString().c_str());
      startServices();
      wifiConnectState = WCS_CONNECTED;
      if (rtcPresent) scheduleNextPrayerAlarm(4);
    }
  }

  // Handle HTTP server requests (always, whether in AP mode or normal WiFi)
  const uint32_t _tHttp = micros();
  g_blocage.uriEnCours[0] = 0;
  server.handleClient();
  if (audio.isRunning() && g_blocage.actif()) {
    const uint32_t d = micros() - _tHttp;
    if (d > g_blocage.httpMaxUs) {
      g_blocage.httpMaxUs = d;
      // server.uri() est efface a la fin du traitement : on lit la copie que
      // requireApiKey() a posee pendant le traitement.
      strncpy(g_blocage.httpUri, g_blocage.uriEnCours[0] ? g_blocage.uriEnCours : "(sans jeton)",
              sizeof(g_blocage.httpUri) - 1);
      g_blocage.httpUri[sizeof(g_blocage.httpUri) - 1] = 0;
    }
  }

  // [AUDIO] Pendant la lecture, on NE fait AUCUNE operation reseau BLOQUANTE :
  // reconnectMQTT() ouvre une connexion TCP vers un broker peut-etre injoignable,
  // ArduinoOTA.handle() peut partir plusieurs secondes -> le decodeur se vide ->
  // l'audio se coupe (3 underruns = stop). La SD a largement le debit (117 ko/s
  // a 1 MHz) ; le vrai tueur, c'est ces blocages-la.
  // [BRUIT BLANC] Sauf pour l'ocean, qui peut durer toute une nuit : rester
  // joignable a distance vaut mieux qu'un souffle parfait.
  if (WiFi.status() == WL_CONNECTED && (!audio.isRunning() || audio.estBruit())) {
    ArduinoOTA.handle();
    if (!mqtt.connected()) reconnectMQTT();
  }

  // mqtt.loop(), LUI, tourne aussi pendant la lecture, et c'est indispensable.
  // Il ne lit que ce qui est DEJA arrive (il teste available() avant de lire) et
  // envoie le ping de maintien ; sans lui, deux choses cassaient pendant un
  // adhan : le bouton « arreter le son » de la page en mosquee n'arrivait jamais,
  // et au bout de quinze secondes le broker coupait la connexion parce qu'il ne
  // recevait plus de ping. On l'a vu en direct le 12/09/2026 : « connecte » passait
  // a false en pleine lecture, et la boite n'obeissait plus a personne.
  // Le seul risque restant est un paquet TCP tronque, borne a une seconde par
  // setSocketTimeout(1) ci-dessus.
  if (WiFi.status() == WL_CONNECTED && mqtt.connected()) mqtt.loop();
  // MQTT : heartbeat status toutes les 30s
  static unsigned long lastMqttStatus = 0;
  if (mqtt.connected() && millis() - lastMqttStatus > 30000) {
    lastMqttStatus = millis();
    mqttPublishStatus();
  }

  // [COUPURES] Retente le Wi-Fi toutes les 60 s s'il est tombe.
  static unsigned long lastWifiRetry = 0;
  // [3.0.51] Pas pendant le BLE : une connexion en fond derange l'appairage
  // (vu au pairBoot, sortie a ~24 s). Il s'arrete seul au bout de 5 min.
  // Ni pendant un son : WiFi.disconnect(true) arrete le pilote et bloque la
  // boucle, le decodeur a faim (meme regle que l'OTA et le MQTT plus haut). Une
  // box sans reseau retentait toutes les 60 s, adhan compris.
  // [DIRECT] Ni quand un telephone est branche sur le Wi-Fi de la box : un
  // essai balaie tous les canaux, et le point d'acces le suit.
  if (wifiConnectState != WCS_CONNECTING && !apRunning && !_bleActive && !audio.isRunning() &&
      !(g_directActif && WiFi.softAPgetStationNum() > 0) &&
      WiFi.status() != WL_CONNECTED && millis() - lastWifiRetry > 60000) {
    lastWifiRetry = millis();
    prefs.begin("adhancfg", true);
    String rSsid = prefs.getString("wifi_ssid", "");
    String rPass = prefs.getString("wifi_pass", "");
    prefs.end();
    if (rSsid.length() > 0) {
      Serial.printf("[COUPURES] Wi-Fi tombe, nouvelle tentative vers '%s'...\n", rSsid.c_str());
      if (g_directActif) {
        WiFi.mode(WIFI_AP_STA);   // [DIRECT] disconnect(true) et STA seul couperaient le point d'acces
      } else {
        WiFi.disconnect(true);
        WiFi.mode(WIFI_STA);
      }
      wifiConnectSSID = rSsid;
      wifiConnectPass = rPass;
      WiFi.begin(rSsid.c_str(), rPass.c_str());
      wifiConnectStart = millis();
      wifiConnectState = WCS_CONNECTING;
    }
  }

  // [COUPURES] Sauvegarde periodique de l'heure (15 min).
  static unsigned long lastEpochSave = 0;
  if (rtcPresent && timeUsable() && millis() - lastEpochSave > 15UL * 60UL * 1000UL) {
    lastEpochSave = millis();
    prefs.begin("adhancfg", false);
    prefs.putULong("last_epoch", rtc.now().unixtime());
    prefs.end();
  }

  // [HEURE] Surveillance de la bascule ete/hiver.
  // Le dernier dimanche d'octobre a 3 h locales, l'offset passe de +120 a +60.
  // L'alarme materielle du RTC a ete programmee en UTC avec l'ANCIEN offset :
  // sans cette replanification, l'adhan suivant partirait avec une heure
  // d'ecart. Un test par minute suffit largement et ne coute rien.
  {
    static unsigned long dernierTestBascule = 0;
    static int dernierOffset = 0x7fffffff;
    if (rtcPresent && millis() - dernierTestBascule > 60000UL) {
      dernierTestBascule = millis();
      DateTime utc = rtc.now();
      if (utc.year() >= 2020 && utc.year() <= 2100) {
        int off = offsetLocalMin(utc);
        if (dernierOffset != 0x7fffffff && off != dernierOffset) {
          Serial.printf("[HEURE] Bascule ete/hiver : offset %+d -> %+d min. Replanification de l'alarme.\n",
                        dernierOffset, off);
          // Les horaires Mawaqit en memoire sont ceux d'HIER, lus dans l'ancien
          // cadran : appliques tels quels apres la bascule, chaque priere
          // partirait avec une heure d'ecart. On les perime : computeNextPrayer()
          // retombe des maintenant sur le calcul (juste, lui).
          prefs.begin("adhancfg", false);
          prefs.putULong("mq_sync_ts", 0);
          prefs.end();
          scheduleNextPrayerAlarm(9);
        }
        dernierOffset = off;
      }
    }
  }

  if (apRunning) {
    // process captive DNS requests so clients are redirected to our AP IP
    dnsServer.processNextRequest();
    // auto-stop after timeout removed: AP will stop only when requested
    // by the UI ("Arrêter AP") or via serial command to avoid unwanted
    // disconnections during configuration.
  }
  // small delay to reduce CPU while idle
  delay(10);
}

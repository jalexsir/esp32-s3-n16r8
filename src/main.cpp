#include <Arduino.h>                                 // основна бібліотека Arduino (pinMode, millis, random, Serial)
#include <Adafruit_NeoPixel.h>                       // керування адресними світлодіодами WS2812 (планка і вбудований RGB)
#include <Wire.h>                                    // шина I2C, по якій підключений екран
#include <U8g2lib.h>                                 // бібліотека малювання на OLED-екрані
#include <WiFi.h>                                    // підключення до Wi-Fi
#include <WiFiClientSecure.h>                        // захищене (HTTPS) з'єднання
#include <HTTPClient.h>                              // готовий HTTP-клієнт для запитів до API
#include <ArduinoJson.h>                             // розбір JSON-відповіді сервера
#include <Preferences.h>                             // збереження маленьких даних у флеш-пам'яті плати
#include <esp_wifi.h>                                // низькорівневі константи Wi-Fi (коди причин розриву)
#include <math.h>                                    // математика: sin, cos, sqrt, pow, hypot
#include <time.h>                                    // робота з датою й часом

// ---------- Wi-Fi та UA Siren API ----------       // розділ: мережа та сервіс тривог
#if __has_include("secrets.h")                       // назва мережі й пароль лежать окремо, поза git
#include "secrets.h"                                 // WIFI_SSID і WIFI_PASS
#else
#error "Скопіюйте include/secrets.example.h як include/secrets.h і впишіть Wi-Fi"
#endif

// API тривог: дзеркало UkraineAlarm v3 без ключа    // документація: https://siren.pp.ua/docs/?api=v3
const char* ALERTS_REGION_ID = "632";                // номер регіону: 632 - Івано-Франківська громада (список: /api/v3/regions)
String alertsUrl() {                                 // збирає повну адресу запиту
  return String("https://siren.pp.ua/api/v3/alerts/") + ALERTS_REGION_ID; // адреса сервісу + номер регіону
}                                                    // кінець alertsUrl

const unsigned long WIFI_RETRY_MS        = 10000;    // як часто повторюємо підключення до Wi-Fi, мс
const unsigned long ALERT_POLL_MS        = 60000;    // як часто питаємо сервер про тривоги, мс (раз на хвилину)
const unsigned long ALERT_STALE_MS       = 5UL * 60UL * 1000UL; // скільки хвилин кеш тривоги вважається свіжим (5 хв)
const unsigned long ALERT_BLINK_HALF_MS  = 250;      // півперіод блимання індикаторів під час тривоги, мс

// ---------- Піни ----------                        // розділ: до яких виводів плати що підключено
#define RGB_PIN 48                                   // вбудований RGB-світлодіод плати
#define LED_PIN 10                                   // звичайний червоний світлодіод на макетці
#define SHOCK_PIN 11                                 // сигнальний пін датчика вібрації KY-031
#define BAR_PIN 12                                   // пін даних (DI) світлодіодної планки
#define BUZZER_PIN 14                                // зумер (через транзистор або резистор 220 Ом)
#define I2C_SDA 8                                    // лінія даних I2C екрана
#define I2C_SCL 9                                    // лінія тактування I2C екрана

#define BAR_COUNT 8                                  // кількість світлодіодів у планці
#define BAR_BRIGHTNESS 30                            // звичайна яскравість планки (0-255)
#define SCREEN_W 128                                 // ширина екрана в пікселях
#define SCREEN_H 64                                  // висота екрана в пікселях

Adafruit_NeoPixel strip(1, RGB_PIN, NEO_GRB + NEO_KHZ800);        // об'єкт вбудованого RGB (1 діод)
Adafruit_NeoPixel bar(BAR_COUNT, BAR_PIN, NEO_GRB + NEO_KHZ800);  // об'єкт планки з 8 діодів
U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, /* reset=*/ U8X8_PIN_NONE); // об'єкт екрана SH1106 (повний буфер, без reset)
Preferences prefs;                                   // об'єкт для збереження даних у флеш-пам'яті

// ---------- Стан тривог, HTTP-статусу та Wi-Fi ---------- // розділ: спільні змінні між потоками
enum AlertLevel { ALERT_NONE = 0, ALERT_YELLOW = 1, ALERT_RED = 2 }; // рівні тривоги: немає, жовта (дрони), червона (ракети)

portMUX_TYPE alertMux = portMUX_INITIALIZER_UNLOCKED; // "замок", щоб два потоки не псували спільні змінні тривоги
volatile AlertLevel activeAlert = ALERT_NONE;        // поточний рівень тривоги (пише потік запитів, читає loop)
char activeSinceIso[40] = {0};                       // час початку тривоги у форматі ISO (текст)
volatile bool showRateLimit429 = false;              // чи показувати екран "забагато запитів (429)"
volatile unsigned long nextRequestAtMs = 0;          // коли можна робити наступний запит
volatile int lastHttpCode = 0;                       // код відповіді останнього запиту (200, 429...), 0 - ще не було
char lastReqTime[12] = "--:--:--";                   // час останнього запиту у форматі ГГ:ХХ:СС

portMUX_TYPE wifiMux = portMUX_INITIALIZER_UNLOCKED; // "замок" для статистики Wi-Fi
volatile uint32_t wifiDisconnectCount = 0;           // скільки разів Wi-Fi розривався
volatile uint8_t lastWifiReason = 0;                 // код причини останнього розриву
volatile unsigned long lastWifiDisconnectMs = 0;     // коли стався останній розрив

// Кеш останнього тривожного стану                   // щоб пережити короткі збої мережі
AlertLevel cachedAlert = ALERT_NONE;                 // останній відомий рівень тривоги
char cachedSinceIso[40] = {0};                       // останній відомий час початку тривоги
unsigned long cachedOkAtMs = 0;                      // коли востаннє успішно отримали відповідь
unsigned long nextAllowedAtMs = 0;                   // раніше цього часу запитувати не можна (після 429)
unsigned long lastRequestAtMs = 0;                   // коли робили останній запит
unsigned long lastWifiAttemptMs = 0;                 // коли востаннє пробували підключитись до Wi-Fi
bool wifiConnectedLogged = false;                    // чи вже вивели в монітор повідомлення про підключення

// ---------- Крапки і літери ----------             // розділ: налаштування крапок та тексту
const int DOTS = 700;                                // кількість крапок (багато, щоб скласти ціле речення)
const unsigned long FRAME_MS = 33;                   // пауза між кадрами анімації (~30 кадрів/с)
const unsigned long HOLD_MS = 2500;                  // скільки мс речення тримається зібраним
const unsigned long DRIFT_MIN_MS = 1200;             // мінімальна пауза розльоту перед наступним збиранням, мс
const float FORM_EASE = 0.14f;                       // швидкість збирання в літери (менше = повільніше)
const float TUBE_R = 1.5f;                           // радіус "трубки" літери в пікселях (товщина шарика)
const float LH = 13.0f;                              // висота скелета літери в пікселях
const float LETTER_GAP = 3.0f;                       // проміжок між літерами, px
const float LINE_PITCH = 18.0f;                      // відстань між рядками речення, px
const int STATUS_H = 9;                              // висота нижнього рядка статусу, px
const int PLAY_H = SCREEN_H - STATUS_H;              // висота робочої зони для крапок і літер (над рядком статусу)
const int PHRASE_LINE_COUNT = 3;                     // речення розбите на 3 рядки
const char* PHRASE_LINES[PHRASE_LINE_COUNT] = {"HAPPY", "NEW", "YEAR"}; // рядки речення HAPPY NEW YEAR
const int NEW_YEAR_YEAR = 2027;                     // рік, що наступає: відлік іде до 1 січня 00:00:00 цього року (за київським часом)
const int MAX_SEGS = 64;                             // максимум відрізків скелета всіх літер разом

struct Pt { float x, y; };                           // точка скелета літери (координати від 0 до 1)
#define BRK {-1.0f, -1.0f}                           // маркер розриву лінії: перо піднято

const Pt L_H[] = {{0, 0}, {0, 1}, BRK, {1, 0}, {1, 1}, BRK, {0, 0.5f}, {1, 0.5f}}; // H: два стовпи і поперечка
const Pt L_A[] = {{0, 1}, {0.1f, 0.5f}, {0.3f, 0.1f}, {0.5f, 0}, {0.7f, 0.1f}, {0.9f, 0.5f}, {1, 1}, BRK, {0.2f, 0.68f}, {0.8f, 0.68f}}; // A: заокруглений дашок і поперечка
const Pt L_P[] = {{0, 1}, {0, 0}, {0.65f, 0}, {0.95f, 0.1f}, {1, 0.25f}, {0.95f, 0.4f}, {0.65f, 0.5f}, {0, 0.5f}}; // P: стовп і заокруглений животик
const Pt L_Y[] = {{0, 0}, {0.5f, 0.5f}, {1, 0}, BRK, {0.5f, 0.5f}, {0.5f, 1}}; // Y: дві гілки і ніжка
const Pt L_N[] = {{0, 1}, {0, 0}, {1, 1}, {1, 0}};   // N: стовп, діагональ, стовп
const Pt L_E[] = {{1, 0}, {0, 0}, {0, 1}, {1, 1}, BRK, {0, 0.5f}, {0.75f, 0.5f}}; // E: хребет, верх, низ і середня лінія
const Pt L_W[] = {{0, 0}, {0.25f, 1}, {0.5f, 0.35f}, {0.75f, 1}, {1, 0}}; // W: зигзаг із чотирьох ліній
const Pt L_R[] = {{0, 1}, {0, 0}, {0.65f, 0}, {0.95f, 0.1f}, {1, 0.25f}, {0.95f, 0.4f}, {0.65f, 0.5f}, {0, 0.5f}, BRK, {0.45f, 0.5f}, {1, 1}}; // R: як P плюс нога

struct Glyph { const Pt* pts; int n; float w; };     // опис літери: масив точок, їх кількість, ширина в пікселях
const Glyph GLYPHS[] = {                             // таблиця всіх використаних літер
  {L_H, sizeof(L_H) / sizeof(Pt), 12},               // літера H, ширина 12 px
  {L_A, sizeof(L_A) / sizeof(Pt), 13},               // літера A, ширина 13 px
  {L_P, sizeof(L_P) / sizeof(Pt), 11},               // літера P, ширина 11 px
  {L_Y, sizeof(L_Y) / sizeof(Pt), 13},               // літера Y, ширина 13 px
  {L_N, sizeof(L_N) / sizeof(Pt), 12},               // літера N, ширина 12 px
  {L_E, sizeof(L_E) / sizeof(Pt), 10},               // літера E, ширина 10 px
  {L_W, sizeof(L_W) / sizeof(Pt), 19},               // літера W, ширина 19 px (найширша)
  {L_R, sizeof(L_R) / sizeof(Pt), 12}                // літера R, ширина 12 px
};                                                   // кінець таблиці літер
const char GLYPH_CHARS[] = "HAPYNEWR";               // які символи відповідають рядкам таблиці (в тому ж порядку)

float px[DOTS], py[DOTS], vx[DOTS], vy[DOTS], dvx[DOTS], dvy[DOTS], tx[DOTS], ty[DOTS]; // позиція, швидкість, швидкість дрейфу і ціль кожної крапки
enum Mode { DRIFT, FORM };                           // режими: вільний дрейф або збирання в літеру
Mode mode = DRIFT;                                   // на старті крапки вільно дрейфують
unsigned long formStartMs = 0;                       // час початку збирання поточної літери
unsigned long lastFrameMs = 0;                       // час останнього намальованого кадру
unsigned long lastScatterMs = 0;                     // коли востаннє розлетілись крапки

// ---------- KY-031 ----------                      // розділ: датчик вібрації
volatile bool shockFlag = false;                     // прапорець "був удар", ставиться в перериванні
unsigned long lastShockMs = 0;                       // час останньої обробленої вібрації
const unsigned long SHOCK_DEBOUNCE_MS = 120;         // ігноруємо повторні спрацювання протягом 120 мс
void IRAM_ATTR onShock() { shockFlag = true; }       // переривання: піднімає прапорець (виконується з RAM)

// ---------- Рандомні хвилі на планці ----------    // розділ: налаштування хвиль
const unsigned long FLOW_STEP_MS = 16;               // як часто оновлюється стрічка, мс

enum WavePattern {                                   // види хвиль
  WAVE_LEFT_TO_RIGHT,                                // зліва направо
  WAVE_RIGHT_TO_LEFT,                                // справа наліво
  WAVE_SPLIT_FROM_POINT,                             // від випадкової точки в обидва боки
  WAVE_CONVERGE_TO_CENTER                            // з країв до середини
};                                                   // кінець переліку хвиль

enum StripPhase { STRIP_WAVE, STRIP_PAUSE };         // фази: хвиля біжить або пауза
StripPhase stripPhase = STRIP_PAUSE;                 // на старті починаємо з паузи
WavePattern wavePattern = WAVE_LEFT_TO_RIGHT;        // поточний вид хвилі
unsigned long phaseStartMs = 0;                      // коли почалась поточна фаза
unsigned long currentPauseMs = 200;                  // тривалість поточної паузи, мс
uint16_t barHue = 0;                                 // колір хвилі (відтінок 0-65535)
float tailRadius = 2.4f;                             // довжина хвоста хвилі в діодах
float waveSpeed = 0.085f;                            // швидкість хвилі
float waveA = 0.0f;                                  // позиція першої хвилі
float waveB = 0.0f;                                  // позиція другої хвилі (для двосторонніх)
float waveOrigin = 3.5f;                             // точка, з якої розходяться хвилі
unsigned long lastFlowMs = 0;                        // коли востаннє оновлювали стрічку

// ---------- Блимання від удару / тривоги ----------// розділ: червоні блимання
bool blinkingActive = false;                         // чи йде зараз блимання після удару
int blinkHalfStepsLeft = 0;                          // скільки напівперіодів (увімк/вимк) лишилось
bool blinkLedState = false;                          // чи горить блимаючий світлодіод
unsigned long lastBlinkToggleMs = 0;                 // коли востаннє перемикали блимання
const unsigned long BLINK_HALF_PERIOD_MS = 110;      // тривалість напівперіоду блимання від удару, мс
bool alertBlinkState = false;                        // стан блимання під час тривоги (увімк/вимк)
unsigned long lastAlertBlinkMs = 0;                  // коли востаннє перемикали тривожне блимання
bool rgbIsOff = true;                                // чи вимкнений вбудований RGB (щоб не оновлювати без потреби)
bool alertIndicatorsOn = false;                      // чи керують індикаторами зараз тривожні блимання (щоб після відбою їх погасити)

float frand(float a, float b) {                      // випадкове дробове число між a і b
  return a + (b - a) * (random(0, 10001) / 10000.0f); // беремо ціле 0..10000, ділимо на 10000 і масштабуємо
}                                                    // кінець frand

// ---------- Події та статистика Wi-Fi ----------   // розділ: слідкуємо за розривами мережі
static const char* disconnectReasonStr(uint8_t reason) { // перетворює код причини розриву на короткий текст
  switch (reason) {                                  // вибір за кодом причини
    case WIFI_REASON_AUTH_EXPIRE:                    // закінчилась автентифікація
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:         // таймаут обміну ключами
    case WIFI_REASON_HANDSHAKE_TIMEOUT:              // загальний таймаут рукостискання
      return "AUTH/HANDSHAKE";                       // усі три - проблеми з паролем чи автентифікацією
#ifdef WIFI_REASON_ASSOC_EXPIRE                      // якщо така константа існує в цій версії SDK
    case WIFI_REASON_ASSOC_EXPIRE:                   // закінчилась асоціація з точкою доступу
#endif                                               // кінець умовної частини
    case WIFI_REASON_ASSOC_TOOMANY:                  // до роутера підключено забагато пристроїв
      return "ASSOC";                                // проблеми з асоціацією
    case WIFI_REASON_BEACON_TIMEOUT:                 // роутер перестав подавати сигнал
      return "BEACON_TIMEOUT";                       // втрачено сигнал роутера
    case WIFI_REASON_NO_AP_FOUND:                    // мережу з такою назвою не знайдено
      return "NO_AP_FOUND";                          // мережі немає в ефірі
    case WIFI_REASON_ASSOC_LEAVE:                    // пристрій сам вийшов із мережі
      return "ASSOC_LEAVE";                          // відключення з боку пристрою
    default:                                         // будь-яка інша причина
      return "OTHER";                                // невідома причина
  }                                                  // кінець switch
}                                                    // кінець disconnectReasonStr

void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info) { // викликається системою при подіях Wi-Fi
  unsigned long now = millis();                      // поточний час для логів
  switch (event) {                                   // що саме сталося
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:           // підключились до роутера
      Serial.printf("[WiFi %lu ms] CONNECTED ch=%d RSSI=%d\n", // друкуємо канал і потужність сигналу
                    now, info.wifi_sta_connected.channel, WiFi.RSSI()); // значення для друку: час, канал, RSSI
      break;                                         // виходимо з цього варіанту
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:              // роутер видав IP-адресу
      Serial.printf("[WiFi %lu ms] GOT_IP %s\n",     // друкуємо отриману адресу
                    now, WiFi.localIP().toString().c_str()); // значення для друку: час і IP
      break;                                         // виходимо з цього варіанту
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {      // зв'язок розірвався
      uint8_t r = info.wifi_sta_disconnected.reason; // код причини розриву
      portENTER_CRITICAL(&wifiMux);                  // входимо в захищену секцію (щоб інший потік не втрутився)
      uint32_t nextCount = wifiDisconnectCount + 1;  // лічильник розривів плюс один
      wifiDisconnectCount = nextCount;               // зберігаємо новий лічильник
      lastWifiReason = r;                            // зберігаємо причину
      lastWifiDisconnectMs = now;                    // зберігаємо час розриву
      portEXIT_CRITICAL(&wifiMux);                   // виходимо із захищеної секції
      wifiConnectedLogged = false;                   // наступне підключення знову виведе повідомлення
      Serial.printf("[WiFi %lu ms] DISCONNECTED #%lu reason=%u (%s)\n", // друкуємо подію розриву
                    now, (unsigned long)nextCount, r, disconnectReasonStr(r)); // значення: час, номер, код, текст
      break;                                         // виходимо з цього варіанту
    }                                                // кінець блоку розриву
    default:                                         // всі інші події
      break;                                         // ігноруємо
  }                                                  // кінець switch
}                                                    // кінець onWiFiEvent

void getWifiStats(uint32_t* outCount, uint8_t* outReason, unsigned long* outLastMs) { // безпечно віддає статистику Wi-Fi
  portENTER_CRITICAL(&wifiMux);                      // входимо в захищену секцію
  if (outCount) *outCount = wifiDisconnectCount;     // віддаємо кількість розривів
  if (outReason) *outReason = lastWifiReason;        // віддаємо останню причину
  if (outLastMs) *outLastMs = lastWifiDisconnectMs;  // віддаємо час останнього розриву
  portEXIT_CRITICAL(&wifiMux);                       // виходимо із захищеної секції
}                                                    // кінець getWifiStats

// ---------- Кеш та API ----------                  // розділ: збереження стану і запити до сервера
void saveAlertCache() {                              // зберігає останній стан тривоги у флеш
  prefs.begin("alerts", false);                      // відкриваємо область "alerts" для запису
  prefs.putUChar("level", (uint8_t)cachedAlert);     // записуємо рівень тривоги
  prefs.putString("since", cachedSinceIso);          // записуємо час початку тривоги
  prefs.end();                                       // закриваємо область
}                                                    // кінець saveAlertCache

void loadAlertCache() {                              // читає збережений стан тривоги при старті
  prefs.begin("alerts", true);                       // відкриваємо область "alerts" лише для читання
  cachedAlert = (AlertLevel)prefs.getUChar("level", (uint8_t)ALERT_NONE); // читаємо рівень (за замовчуванням - немає)
  String s = prefs.getString("since", "");           // читаємо час початку (за замовчуванням - порожньо)
  strlcpy(cachedSinceIso, s.c_str(), sizeof(cachedSinceIso)); // копіюємо рядок у буфер безпечно
  prefs.end();                                       // закриваємо область
}                                                    // кінець loadAlertCache

void setAlertState(AlertLevel lvl, const char* sinceIso, bool rateLimit429, unsigned long retryAtMs) { // потік запитів публікує стан для loop
  portENTER_CRITICAL(&alertMux);                     // входимо в захищену секцію
  activeAlert = lvl;                                 // рівень тривоги
  strlcpy(activeSinceIso, sinceIso ? sinceIso : "", sizeof(activeSinceIso)); // час початку (або порожньо)
  showRateLimit429 = rateLimit429;                   // чи показувати екран 429
  nextRequestAtMs = retryAtMs;                       // коли наступний запит
  portEXIT_CRITICAL(&alertMux);                      // виходимо із захищеної секції
}                                                    // кінець setAlertState

AlertLevel getAlertState(char* outSince, size_t len, bool* outRateLimit429, unsigned long* outNextMs) { // loop безпечно читає стан тривоги
  portENTER_CRITICAL(&alertMux);                     // входимо в захищену секцію
  AlertLevel lvl = activeAlert;                      // беремо рівень тривоги
  if (outSince && len > 0) strlcpy(outSince, activeSinceIso, len); // копіюємо час початку
  if (outRateLimit429) *outRateLimit429 = showRateLimit429; // віддаємо прапорець 429
  if (outNextMs) *outNextMs = nextRequestAtMs;       // віддаємо час наступного запиту
  portEXIT_CRITICAL(&alertMux);                      // виходимо із захищеної секції
  return lvl;                                        // повертаємо рівень тривоги
}                                                    // кінець getAlertState

time_t parseIsoUtc(const char* iso) {                // перетворює текст "2026-12-19T14:00:00Z" на число секунд (UTC)
  if (!iso || !iso[0]) return 0;                     // порожній рядок - результату немає
  int yr, mo, dy, hr, mn, sc;                        // рік, місяць, день, година, хвилина, секунда
  if (sscanf(iso, "%d-%d-%dT%d:%d:%d", &yr, &mo, &dy, &hr, &mn, &sc) != 6) return 0; // розбираємо текст; якщо не вийшло - 0
  // Рахуємо самі, без зміни TZ: він спільний для обох потоків // інакше інший потік міг би на мить побачити час UTC
  if (mo <= 2) { yr--; mo += 12; }                   // рік починаємо з березня, щоб 29 лютого було останнім днем
  long days = 365L * yr + yr / 4 - yr / 100 + yr / 400 + (153 * (mo - 3) + 2) / 5 + dy - 1 - 719468L; // дні від 1970-01-01
  return (time_t)days * 86400 + hr * 3600L + mn * 60 + sc; // секунди з 1970 року (UTC)
}                                                    // кінець parseIsoUtc

AlertLevel cachedFreshLevel(unsigned long now) {     // віддає кешовану тривогу, якщо вона ще свіжа
  if (cachedAlert != ALERT_NONE && cachedOkAtMs > 0 && (now - cachedOkAtMs) <= ALERT_STALE_MS) { // є тривога, відповідь була, і не застаріла
    return cachedAlert;                              // віддаємо кешований рівень
  }                                                  // кінець умови
  return ALERT_NONE;                                 // інакше вважаємо, що тривоги немає
}                                                    // кінець cachedFreshLevel

unsigned long computeWaitUntil(unsigned long now) {  // рахує, коли можна робити наступний запит
  unsigned long waitUntil = nextAllowedAtMs;         // починаємо з часу, встановленого після помилки 429
  if (lastRequestAtMs > 0 && lastRequestAtMs + ALERT_POLL_MS > waitUntil) { // якщо звичайний інтервал між запитами ще не минув
    waitUntil = lastRequestAtMs + ALERT_POLL_MS;     // чекаємо до кінця інтервалу
  }                                                  // кінець умови
  return (waitUntil > now) ? waitUntil : now;        // якщо час уже настав - повертаємо "зараз"
}                                                    // кінець computeWaitUntil

void recordRequest(int code) {                       // запам'ятовує код відповіді та час запиту для рядка статусу
  char buf[12] = "--:--:--";                         // текст часу (поки годинник не синхронізований)
  time_t t = time(nullptr);                          // поточний час із годинника плати
  if (t > 1700000000) {                              // якщо годинник уже синхронізований з інтернетом
    struct tm lt;                                    // структура місцевого часу
    localtime_r(&t, &lt);                            // переводимо секунди у місцевий час
    strftime(buf, sizeof(buf), "%H:%M:%S", &lt);     // форматуємо як ГГ:ХХ:СС
  }                                                  // кінець перевірки годинника
  portENTER_CRITICAL(&alertMux);                     // входимо в захищену секцію
  lastHttpCode = code;                               // зберігаємо код відповіді
  strlcpy(lastReqTime, buf, sizeof(lastReqTime));    // зберігаємо час запиту
  portEXIT_CRITICAL(&alertMux);                      // виходимо із захищеної секції
}                                                    // кінець recordRequest

void publishAfterError(unsigned long now) {          // публікує стан після невдалого запиту
  AlertLevel fresh = cachedFreshLevel(now);          // останній відомий рівень, якщо він не старший за ALERT_STALE_MS
  setAlertState(fresh, fresh != ALERT_NONE ? cachedSinceIso : "", false, now + ALERT_POLL_MS); // публікуємо його для loop
}                                                    // кінець publishAfterError

void fetchAlertLevelOnce(unsigned long now) {        // робить один запит до сервера і оновлює стан тривоги
  if (WiFi.status() != WL_CONNECTED) return;         // без Wi-Fi запит неможливий

  unsigned long waitUntil = computeWaitUntil(now);   // коли можна запитувати
  if (now < waitUntil) {                             // ще рано для нового запиту
    AlertLevel fresh = cachedFreshLevel(now);        // беремо кешований рівень, якщо він свіжий
    bool keep429 = showRateLimit429 && (now < nextAllowedAtMs); // чи ще діє очікування після 429
    setAlertState(fresh, fresh != ALERT_NONE ? cachedSinceIso : "", keep429, nextAllowedAtMs > now ? nextAllowedAtMs : waitUntil); // публікуємо кешований стан
    return;                                          // виходимо без запиту
  }                                                  // кінець блоку очікування

  lastRequestAtMs = now;                             // запам'ятовуємо час запиту

  WiFiClientSecure client;                           // захищений клієнт
  client.setInsecure();                              // не перевіряємо сертифікат сервера (простіше, але менш безпечно)
  HTTPClient http;                                   // HTTP-клієнт
  http.setTimeout(5000);                             // максимум 5 секунд очікування відповіді
  http.begin(client, alertsUrl());                   // готуємо запит за адресою регіону
  http.addHeader("Accept", "application/json");      // просимо відповідь у форматі JSON

  int code = http.GET();                             // виконуємо запит; code - код відповіді (200, 429...)
  recordRequest(code);                               // зберігаємо код і час запиту для рядка статусу
  String payload = (code > 0) ? http.getString() : ""; // читаємо тіло відповіді, якщо запит вдався
  http.end();                                        // закриваємо з'єднання

  if (code == 429) {                                 // сервер каже "забагато запитів"
    int sec = 60;                                    // за замовчуванням чекаємо 60 секунд
    int idx = payload.indexOf("second");             // шукаємо в тексті слово "second"
    if (idx > 0) {                                   // якщо знайшли
      int start = idx - 1;                           // йдемо назад від слова
      while (start >= 0 && isdigit((unsigned char)payload[start])) start--; // пропускаємо цифри, поки вони йдуть
      int parsed = payload.substring(start + 1, idx).toInt(); // перетворюємо знайдені цифри на число
      if (parsed > 0) sec = parsed;                  // якщо число коректне - використовуємо його
    }                                                // кінець пошуку числа
    nextAllowedAtMs = now + (unsigned long)(sec + 2) * 1000UL; // наступний запит через sec+2 секунди
    saveAlertCache();                                // зберігаємо кеш у флеш
    AlertLevel fresh = cachedFreshLevel(now);        // беремо свіжий кешований рівень
    setAlertState(fresh, fresh != ALERT_NONE ? cachedSinceIso : "", true, nextAllowedAtMs); // публікуємо стан із прапорцем 429
    Serial.printf("Alerts: 429, wait %d s\n", sec + 2); // повідомляємо в монітор
    return;                                          // виходимо
  }                                                  // кінець обробки 429

  if (code != 200) {                                 // будь-яка інша помилка
    saveAlertCache();                                // зберігаємо кеш
    publishAfterError(now);                          // помилка - це не відбій: тримаємо останній відомий стан
    Serial.printf("Alerts: HTTP %d, keep last state\n", code); // повідомляємо код помилки
    return;                                          // виходимо
  }                                                  // кінець обробки помилки

  JsonDocument doc;                                  // контейнер для розібраного JSON
  DeserializationError err = deserializeJson(doc, payload); // розбираємо відповідь сервера
  if (err) {                                         // JSON пошкоджений
    saveAlertCache();                                // зберігаємо кеш
    publishAfterError(now);                          // помилка - це не відбій: тримаємо останній відомий стан
    Serial.printf("Alerts: JSON error %s\n", err.c_str()); // друкуємо причину помилки
    return;                                          // виходимо
  }                                                  // кінець обробки помилки JSON

  AlertLevel foundLevel = ALERT_NONE;                // найвищий знайдений рівень тривоги
  time_t earliestTs = 0;                             // найраніший час початку (секунди)
  char earliestIso[40] = {0};                        // найраніший час початку (текст)

  auto processRegion = [&](JsonObject region) {      // функція, що розбирає один регіон із відповіді
    JsonArray active = region["activeAlerts"].as<JsonArray>(); // список активних тривог регіону
    if (active.isNull()) return;                     // немає списку - виходимо
    for (JsonObject alert : active) {                // перебираємо кожну тривогу
      const char* type = alert["type"] | "";         // тип тривоги (текст)
      if (strcasecmp(type, "AIR") != 0) continue;    // цікавить лише повітряна тривога (AIR)

      JsonArray levels = alert["activeAlertLevels"].as<JsonArray>(); // список рівнів небезпеки
      const char* fallbackTime = alert["lastUpdate"] | ""; // запасний час - останнє оновлення

      if (levels.isNull() || levels.size() == 0) {   // рівнів немає
        AlertLevel lvl = ALERT_RED;                  // вважаємо тривогу червоною
        if (lvl > foundLevel) { foundLevel = lvl; earliestTs = 0; earliestIso[0] = '\0'; } // якщо рівень вищий за знайдений - скидаємо час
        time_t ts = parseIsoUtc(fallbackTime);       // перетворюємо запасний час на секунди
        if (lvl == foundLevel && ts > 0 && (earliestTs == 0 || ts < earliestTs)) { // якщо цей час раніший за збережений
          earliestTs = ts;                           // запам'ятовуємо секунди
          strlcpy(earliestIso, fallbackTime, sizeof(earliestIso)); // запам'ятовуємо текст часу
        }                                            // кінець порівняння часу
        continue;                                    // переходимо до наступної тривоги
      }                                              // кінець випадку без рівнів

      for (JsonObject l : levels) {                  // перебираємо рівні небезпеки
        const char* lvlStr = l["alertLevel"] | "";   // назва рівня ("red" або "yellow")
        AlertLevel lvl = ALERT_NONE;                 // початково - немає
        if (strcasecmp(lvlStr, "red") == 0) lvl = ALERT_RED; // "red" - червона
        else if (strcasecmp(lvlStr, "yellow") == 0) lvl = ALERT_YELLOW; // "yellow" - жовта
        else continue;                               // інші рівні ігноруємо

        const char* created = l["createdAt"] | fallbackTime; // час створення рівня (або запасний)
        if (lvl > foundLevel) {                      // знайшли небезпечніший рівень
          foundLevel = lvl;                          // запам'ятовуємо його
          earliestTs = 0;                            // скидаємо час початку
          earliestIso[0] = '\0';                     // очищаємо текст часу
        }                                            // кінець оновлення рівня
        if (lvl == foundLevel) {                     // рівень збігається з найвищим
          time_t ts = parseIsoUtc(created);          // секунди часу створення
          if (ts > 0 && (earliestTs == 0 || ts < earliestTs)) { // якщо цей час раніший за збережений
            earliestTs = ts;                         // запам'ятовуємо секунди
            strlcpy(earliestIso, created, sizeof(earliestIso)); // запам'ятовуємо текст часу
          }                                          // кінець порівняння часу
        }                                            // кінець блоку найвищого рівня
      }                                              // кінець циклу по рівнях
    }                                                // кінець циклу по тривогах
  };                                                 // кінець функції processRegion

  if (doc.is<JsonArray>()) {                         // відповідь - масив регіонів
    for (JsonObject r : doc.as<JsonArray>()) processRegion(r); // обробляємо кожен регіон
  } else if (doc.is<JsonObject>()) {                 // або відповідь - один регіон
    processRegion(doc.as<JsonObject>());             // обробляємо його
  }                                                  // кінець розбору відповіді

  cachedAlert = foundLevel;                          // зберігаємо знайдений рівень у кеш
  strlcpy(cachedSinceIso, foundLevel != ALERT_NONE ? earliestIso : "", sizeof(cachedSinceIso)); // зберігаємо час початку (лише якщо є тривога)
  cachedOkAtMs = now;                                // запам'ятовуємо момент успішної відповіді
  nextAllowedAtMs = 0;                               // знімаємо обмеження після 429
  saveAlertCache();                                  // зберігаємо кеш у флеш
  setAlertState(cachedAlert, cachedSinceIso, false, now + ALERT_POLL_MS); // публікуємо новий стан для loop
  Serial.printf("Alerts: level=%d since=%s\n", (int)cachedAlert, cachedSinceIso); // повідомляємо результат у монітор
}                                                    // кінець fetchAlertLevelOnce

void alertsTask(void* param) {                       // окремий потік, що в фоні питає сервер про тривоги
  (void)param;                                       // параметр не використовується
  configTzTime("EET-2EEST,M3.5.0/3,M10.5.0/4", "pool.ntp.org", "time.nist.gov"); // синхронізуємо годинник через інтернет, пояс Києва
  for (;;) {                                         // нескінченний цикл
    unsigned long now = millis();                    // поточний час
    if (WiFi.status() == WL_CONNECTED) {             // якщо є Wi-Fi
      fetchAlertLevelOnce(now);                      // робимо запит (сам вирішить, чи вже час)
    }                                                // кінець перевірки Wi-Fi
    vTaskDelay(pdMS_TO_TICKS(1000));                 // чекаємо 1 секунду до наступної перевірки
  }                                                  // кінець нескінченного циклу
}                                                    // кінець alertsTask

void startWiFiConnect(unsigned long now) {           // починає підключення до Wi-Fi
  WiFi.mode(WIFI_STA);                               // режим клієнта (підключаємось до роутера)
  WiFi.setSleep(false);                              // вимикаємо енергозбереження для стабільнішого зв'язку
  WiFi.begin(WIFI_SSID, WIFI_PASS);                  // запускаємо підключення
  lastWifiAttemptMs = now;                           // запам'ятовуємо час спроби
  wifiConnectedLogged = false;                       // наступне успішне підключення виведе повідомлення
  Serial.printf("Wi-Fi: connecting to %s\n", WIFI_SSID); // повідомляємо в монітор
}                                                    // кінець startWiFiConnect

void updateWiFi() {                                  // слідкує за станом Wi-Fi і перепідключає при потребі
  if (WiFi.status() == WL_CONNECTED) {               // якщо підключені
    if (!wifiConnectedLogged) {                      // і ще не повідомляли про це
      wifiConnectedLogged = true;                    // тепер повідомили
      Serial.printf("Wi-Fi connected, IP: %s, RSSI: %d\n", // друкуємо IP і потужність сигналу
                    WiFi.localIP().toString().c_str(), WiFi.RSSI()); // значення: IP та RSSI
    }                                                // кінець блоку повідомлення
    return;                                          // підключені - більше нічого не робимо
  }                                                  // кінець блоку "підключені"
  unsigned long now = millis();                      // поточний час
  if (now - lastWifiAttemptMs >= WIFI_RETRY_MS) startWiFiConnect(now); // якщо пройшло 10 с з останньої спроби - пробуємо знову
}                                                    // кінець updateWiFi

// ---------- Крапки та рендер екрана ----------     // розділ: анімація крапок і екрани статусу
void initDots() {                                    // початкове розкидання крапок по екрану
  for (int i = 0; i < DOTS; i++) {                   // перебираємо всі крапки
    px[i] = frand(0.0f, SCREEN_W - 2.0f);            // випадкова позиція по X
    py[i] = frand(0.0f, PLAY_H - 2.0f);              // випадкова позиція по Y (над рядком статусу)
    float a = frand(0.0f, 2.0f * PI), v = frand(0.08f, 0.35f); // випадковий напрямок і мала швидкість дрейфу
    dvx[i] = vx[i] = cosf(a) * v;                    // складова швидкості по X (дрейф = поточна)
    dvy[i] = vy[i] = sinf(a) * v;                    // складова швидкості по Y
  }                                                  // кінець циклу
}                                                    // кінець initDots

int glyphIndex(char c) {                             // знаходить номер літери в таблиці за символом
  for (int g = 0; GLYPH_CHARS[g]; g++) if (GLYPH_CHARS[g] == c) return g; // йдемо по рядку символів; збіг - повертаємо номер
  return -1;                                         // не знайдено (наприклад, пробіл)
}                                                    // кінець glyphIndex

float distToSeg(float x, float y, float x0, float y0, float ux, float uy, float l) { // відстань від точки (x,y) до відрізка
  float t = (x - x0) * ux + (y - y0) * uy;           // проєкція точки на лінію відрізка
  t = fminf(fmaxf(t, 0.0f), l);                      // обмежуємо проєкцію межами відрізка
  return hypotf(x0 + ux * t - x, y0 + uy * t - y);   // відстань до найближчої точки відрізка
}                                                    // кінець distToSeg

// Розкладає крапки по контуру "надутих трубок" усього речення (рахується один раз при старті)
void buildPhraseTargets() {                          // рахує цільову точку кожної крапки для всього речення
  static float ax[MAX_SEGS], ay[MAX_SEGS], ux[MAX_SEGS], uy[MAX_SEGS], len[MAX_SEGS], wt[MAX_SEGS]; // відрізки: початок, напрям, довжина, вага
  static int lid[MAX_SEGS];                          // номер літери, якій належить відрізок
  int n = 0;                                         // скільки відрізків зібрали
  int letterNo = 0;                                  // порядковий номер літери в реченні
  float total = 0.0f;                                // сума ваг усіх відрізків
  float top = (PLAY_H - PHRASE_LINE_COUNT * LINE_PITCH) / 2.0f; // верхній відступ: текст по центру робочої зони
  for (int ln = 0; ln < PHRASE_LINE_COUNT; ln++) {   // перебираємо рядки речення
    const char* txt = PHRASE_LINES[ln];              // текст рядка
    float lineW = 0.0f;                              // ширина рядка в пікселях
    int cnt = 0;                                     // кількість літер у рядку
    for (const char* p = txt; *p; p++) {             // рахуємо ширину рядка
      int g = glyphIndex(*p);                        // номер літери в таблиці
      if (g < 0) continue;                           // невідомі символи пропускаємо
      lineW += GLYPHS[g].w + 2.0f * TUBE_R;          // ширина літери разом із товщиною трубки
      cnt++;                                         // ще одна літера
    }                                                // кінець підрахунку ширини
    lineW += LETTER_GAP * (cnt - 1);                 // додаємо проміжки між літерами
    float x = (SCREEN_W - lineW) / 2.0f;             // лівий край рядка (по центру екрана)
    float yTop = top + ln * LINE_PITCH + (LINE_PITCH - LH) / 2.0f; // верх скелета літер цього рядка
    for (const char* p = txt; *p; p++) {             // розставляємо літери рядка
      int g = glyphIndex(*p);                        // номер літери в таблиці
      if (g < 0) continue;                           // невідомі символи пропускаємо
      const Glyph& G = GLYPHS[g];                    // опис літери
      float gx = x + TUBE_R;                         // лівий край скелета літери
      for (int k = 0; k + 1 < G.n; k++) {            // перебираємо пари сусідніх точок скелета
        Pt a = G.pts[k], b = G.pts[k + 1];           // початок і кінець відрізка
        if (a.x < 0 || b.x < 0) continue;            // розрив лінії - відрізка немає
        float x0 = gx + a.x * G.w, y0 = yTop + a.y * LH; // піксельні координати початку відрізка
        float x1 = gx + b.x * G.w, y1 = yTop + b.y * LH; // піксельні координати кінця відрізка
        float l = hypotf(x1 - x0, y1 - y0);          // довжина відрізка
        if (l < 0.01f || n >= MAX_SEGS) continue;    // нульові відрізки і переповнення пропускаємо
        ax[n] = x0; ay[n] = y0; ux[n] = (x1 - x0) / l; uy[n] = (y1 - y0) / l; // початок і одиничний напрямок відрізка
        len[n] = l; wt[n] = l + 1.6f * TUBE_R; lid[n] = letterNo; total += wt[n]; n++; // довжина, вага, номер літери, сума ваг
      }                                              // кінець відрізків літери
      letterNo++;                                    // наступна літера
      x += G.w + 2.0f * TUBE_R + LETTER_GAP;         // зсуваємо курсор до наступної літери
    }                                                // кінець літер рядка
  }                                                  // кінець рядків
  for (int i = 0; i < DOTS; i++) {                   // розподіляємо кожну крапку
    float d = (i + 0.5f) / DOTS * total;             // позиція крапки в загальній "довжині" всього речення
    int k = 0;                                       // номер відрізка, на який потрапила крапка
    while (k < n - 1 && d > wt[k]) { d -= wt[k]; k++; } // шукаємо цей відрізок, віднімаючи пройдені ваги
    float s0 = d / wt[k] * (len[k] + 2.0f * TUBE_R) - TUBE_R; // початкова позиція вздовж відрізка (з виступом на кінці)
    float side = (i & 1) ? 1.0f : -1.0f;             // парні крапки на одному краю трубки, непарні - на іншому
    for (int a = 0; a < 6; a++) {                    // до 6 спроб знайти місце не всередині сусідньої трубки
      float s = s0;                                  // на першій спробі беремо розраховану позицію
      if (a > 0) {                                   // на повторних спробах
        float f = (i + 1) * 0.6180339887f * (a + 1); // псевдовипадкове число на основі золотого перерізу
        s = (f - floorf(f)) * (len[k] + 2.0f * TUBE_R) - TUBE_R; // нова позиція вздовж того ж відрізка
      }                                              // кінець повторної спроби
      float rr = TUBE_R;                             // товщина трубки в цій точці (за замовчуванням повна)
      if (s < 0) rr = sqrtf(fmaxf(0.0f, TUBE_R * TUBE_R - s * s)); // на початку звужуємо до півкола
      else if (s > len[k]) rr = sqrtf(fmaxf(0.0f, TUBE_R * TUBE_R - (s - len[k]) * (s - len[k]))); // на кінці теж півколо
      float off = side * rr;                         // зсув поперек: крапка на краю трубки
      float x = ax[k] + ux[k] * s - uy[k] * off;     // X точки: вздовж лінії + поперек
      float y = ay[k] + uy[k] * s + ux[k] * off;     // Y точки: вздовж лінії + поперек
      bool ok = true;                                // припускаємо, що точка підходить
      for (int m = 0; m < n && ok; m++) {            // перевіряємо інші відрізки тієї самої літери
        if (m == k || lid[m] != lid[k]) continue;    // свій відрізок і відрізки інших літер не перевіряємо
        if (distToSeg(x, y, ax[m], ay[m], ux[m], uy[m], len[m]) < TUBE_R - 0.8f) ok = false; // всередині чужої трубки - не підходить
      }                                              // кінець перевірки сусідів
      if (ok || a == 5) { tx[i] = x; ty[i] = y; break; } // підходить (або це остання спроба): зберігаємо ціль
    }                                                // кінець спроб
  }                                                  // кінець циклу по крапках
}                                                    // кінець buildPhraseTargets

void scatterDots(float vMin, float vMax) {           // розкидає крапки врізнобіч і вмикає дрейф
  for (int i = 0; i < DOTS; i++) {                   // для кожної крапки
    float a = frand(0.0f, 2.0f * PI), v = frand(vMin, vMax); // випадковий напрямок і швидкість
    vx[i] = cosf(a) * v; vy[i] = sinf(a) * v;        // швидкість по X і по Y
  }                                                  // кінець циклу
  mode = DRIFT;                                      // переходимо в режим вільного дрейфу
  lastScatterMs = millis();                          // запам'ятовуємо момент розльоту
}                                                    // кінець scatterDots

void formPhrase() {                                  // збирає всі крапки в усе речення одразу
  mode = FORM;                                       // вмикаємо збирання в літери
  formStartMs = millis();                            // запам'ятовуємо час початку
}                                                    // кінець formPhrase

void drawStatusLine() {                              // малює внизу екрана маленький рядок: код відповіді та час запиту
  char buf[24];                                      // буфер для тексту
  portENTER_CRITICAL(&alertMux);                     // входимо в захищену секцію
  int code = lastHttpCode;                           // копіюємо код відповіді
  char tm[12];                                       // копія часу запиту
  strlcpy(tm, lastReqTime, sizeof(tm));              // копіюємо час запиту
  portEXIT_CRITICAL(&alertMux);                      // виходимо із захищеної секції
  if (code == 0) snprintf(buf, sizeof(buf), "--- %s", tm); // запитів ще не було
  else snprintf(buf, sizeof(buf), "%d %s", code, tm); // формат: "200 20:22:15" або "429 20:22:15"
  u8g2.setFont(u8g2_font_5x7_tr);                    // маленький шрифт 5x7
  int w = u8g2.getStrWidth(buf);                     // ширина тексту в пікселях
  u8g2.drawStr((SCREEN_W - w) / 2, SCREEN_H - 1, buf); // малюємо по центру в нижньому рядку
}                                                    // кінець drawStatusLine

void renderWiFiOfflineScreen(uint32_t drops, uint8_t reason) { // екран "Wi-Fi відсутній" із статистикою розривів
  u8g2.clearBuffer();                                // очищаємо буфер екрана
  u8g2.setFont(u8g2_font_6x13_t_cyrillic);           // шрифт із підтримкою кирилиці

  const char* line1 = "Wi-Fi: OFF";                  // перший рядок тексту
  int w1 = u8g2.getUTF8Width(line1);                 // ширина рядка в пікселях
  u8g2.drawUTF8((SCREEN_W - w1) / 2, 16, line1);     // малюємо по центру на висоті 16

  char line2[40];                                    // буфер для другого рядка
  snprintf(line2, sizeof(line2), "Розривів: %lu", (unsigned long)drops); // формуємо текст із кількістю розривів
  int w2 = u8g2.getUTF8Width(line2);                 // ширина другого рядка
  u8g2.drawUTF8((SCREEN_W - w2) / 2, 31, line2);     // малюємо по центру на висоті 31

  char line3[40];                                    // буфер для третього рядка
  snprintf(line3, sizeof(line3), "Код: %u (%s)", reason, disconnectReasonStr(reason)); // формуємо текст із кодом і причиною
  int w3 = u8g2.getUTF8Width(line3);                 // ширина третього рядка
  u8g2.drawUTF8((SCREEN_W - w3) / 2, 46, line3);     // малюємо по центру на висоті 46

  drawStatusLine();                                  // внизу - код і час останнього запиту
  u8g2.sendBuffer();                                 // відправляємо кадр на екран
}                                                    // кінець renderWiFiOfflineScreen


void renderAlertScreen(AlertLevel lvl, const char* sinceIso) { // екран тривоги
  u8g2.clearBuffer();                                // очищаємо буфер екрана
  u8g2.setFont(u8g2_font_6x13_t_cyrillic);           // шрифт із підтримкою кирилиці
  const char* line1 = (lvl == ALERT_RED) ? "Ракетна небезпека" : "Дронова небезпека"; // текст залежить від рівня тривоги
  int w1 = u8g2.getUTF8Width(line1);                 // ширина рядка в пікселях
  u8g2.drawUTF8((SCREEN_W - w1) / 2, 28, line1);     // малюємо по центру на висоті 28

  time_t since = sinceIso ? parseIsoUtc(sinceIso) : 0; // час початку тривоги із сервера (UTC) у секундах
  if (since > 0) {                                   // якщо відомий час початку тривоги
    struct tm lt;                                    // структура місцевого часу
    localtime_r(&since, &lt);                        // переводимо в київський час (літній/зимовий - автоматично)
    char buf[32];                                    // буфер для тексту "З ГГ:ХХ"
    snprintf(buf, sizeof(buf), "З %02d:%02d", lt.tm_hour, lt.tm_min); // формуємо текст
    int w2 = u8g2.getUTF8Width(buf);                 // ширина другого рядка
    u8g2.drawUTF8((SCREEN_W - w2) / 2, 48, buf);     // малюємо по центру на висоті 48
  }                                                  // кінець блоку часу
  drawStatusLine();                                  // внизу - код і час останнього запиту
  u8g2.sendBuffer();                                 // відправляємо кадр на екран
}                                                    // кінець renderAlertScreen

long secondsToNewYear() {                            // скільки секунд лишилось до Нового Року (-1 = час ще не синхронізований, 0 = вже настав)
  time_t now = time(nullptr);                        // поточний час із годинника плати
  if (now < 1700000000) return -1;                   // годинник ще не синхронізований з інтернетом
  struct tm target = {};                             // структура дати Нового Року (спочатку все нулі)
  target.tm_year = NEW_YEAR_YEAR - 1900;             // рік (у struct tm рахується від 1900)
  target.tm_mon = 0;                                 // місяць: січень
  target.tm_mday = 1;                                // число: 1
  target.tm_isdst = -1;                              // літній/зимовий час визначить сама бібліотека
  time_t t = mktime(&target);                        // момент Нового Року в секундах (за київським поясом)
  long d = (long)(t - now);                          // різниця в секундах
  return d > 0 ? d : 0;                              // якщо різниця від'ємна - Новий Рік уже настав
}                                                    // кінець secondsToNewYear

void renderCountdownScreen(long sec) {               // малює екран зворотного відліку до Нового Року
  u8g2.clearBuffer();                                // очищаємо буфер екрана
  u8g2.setFont(u8g2_font_6x13_t_cyrillic);           // шрифт із підтримкою кирилиці
  const char* l1 = "До Нового Року";                 // перший рядок напису
  int w1 = u8g2.getUTF8Width(l1);                    // ширина першого рядка в пікселях
  u8g2.drawUTF8((SCREEN_W - w1) / 2, 12, l1);        // малюємо перший рядок по центру
  char l2[32];                                       // буфер другого рядка
  if (sec < 0) snprintf(l2, sizeof(l2), "залишилось");           // час ще невідомий: тільки слово
  else snprintf(l2, sizeof(l2), "залишилось %ld дн.", sec / 86400); // інакше додаємо кількість повних днів
  int w2 = u8g2.getUTF8Width(l2);                    // ширина другого рядка
  u8g2.drawUTF8((SCREEN_W - w2) / 2, 27, l2);        // малюємо другий рядок по центру
  char tm[16];                                       // буфер для годин:хвилин:секунд
  if (sec < 0) snprintf(tm, sizeof(tm), "--:--:--"); // час невідомий: прочерки
  else snprintf(tm, sizeof(tm), "%02ld:%02ld:%02ld", (sec % 86400) / 3600, (sec % 3600) / 60, sec % 60); // ГГ:ХХ:СС без днів
  u8g2.setFont(u8g2_font_logisoso16_tn);             // великий шрифт цифр
  int w3 = u8g2.getStrWidth(tm);                     // ширина відліку в пікселях
  u8g2.drawStr((SCREEN_W - w3) / 2, 52, tm);         // малюємо відлік по центру
  drawStatusLine();                                  // внизу - код і час останнього запиту
  u8g2.sendBuffer();                                 // відправляємо кадр на екран
}                                                    // кінець renderCountdownScreen

void renderDots() {                                  // оновлює рух крапок і малює кадр
  if (mode == FORM && millis() - formStartMs >= HOLD_MS) scatterDots(1.2f, 3.0f); // час вийшов: літера розсипається

  u8g2.clearBuffer();                                // очищаємо буфер екрана
  for (int i = 0; i < DOTS; i++) {                   // обробляємо кожну крапку
    if (mode == FORM) {                              // режим збирання в літеру
      px[i] += (tx[i] - px[i]) * FORM_EASE;          // зсуваємо X на частину відстані до цілі
      py[i] += (ty[i] - py[i]) * FORM_EASE;          // зсуваємо Y на частину відстані до цілі
    } else {                                         // режим вільного дрейфу
      px[i] += vx[i]; py[i] += vy[i];                // рух по X і по Y
      if (px[i] < 0)                 { px[i] = 0;               vx[i] = -vx[i]; dvx[i] =  fabsf(dvx[i]); } // ліва стіна: відбиваємось
      else if (px[i] > SCREEN_W - 2) { px[i] = SCREEN_W - 2.0f; vx[i] = -vx[i]; dvx[i] = -fabsf(dvx[i]); } // права стіна
      if (py[i] < 0)                 { py[i] = 0;               vy[i] = -vy[i]; dvy[i] =  fabsf(dvy[i]); } // верхня стіна
      else if (py[i] > PLAY_H - 2)   { py[i] = PLAY_H - 2.0f;   vy[i] = -vy[i]; dvy[i] = -fabsf(dvy[i]); } // нижня межа: над рядком статусу
      vx[i] += (dvx[i] - vx[i]) * 0.05f;             // швидкість плавно повертається до повільного дрейфу, X
      vy[i] += (dvy[i] - vy[i]) * 0.05f;             // те саме для Y
    }                                                // кінець розгалуження режимів
    int ix = (int)(px[i] + 0.5f), iy = (int)(py[i] + 0.5f); // округляємо позицію до цілих пікселів
    if (mode == FORM) u8g2.drawPixel(ix, iy);        // в літері: тонкі крапки, щоб було видно об'єм трубки
    else if (i % 5 == 0) u8g2.drawBox(ix, iy, 2, 2); // у дрейфі: кожна п'ята крапка велика (2x2)
    else u8g2.drawPixel(ix, iy);                     // а решта - маленькі (1 піксель)
  }                                                  // кінець циклу по крапках
  drawStatusLine();                                  // внизу - код і час останнього запиту
  u8g2.sendBuffer();                                 // відправляємо готовий кадр на екран
}                                                    // кінець renderDots

// ---------- Індикатори ----------                  // розділ: світлодіоди-індикатори
void setAllIndicatorsRgb(uint8_t r, uint8_t g, uint8_t b, bool extOn) { // задає один колір усім індикаторам і вмикає/вимикає червоний світлодіод
  strip.setPixelColor(0, strip.Color(r, g, b));      // колір вбудованого RGB
  strip.show();                                      // відправляємо колір на вбудований RGB
  rgbIsOff = (r == 0 && g == 0 && b == 0);           // запам'ятовуємо, чи він вимкнений
  for (int i = 0; i < BAR_COUNT; i++) bar.setPixelColor(i, bar.Color(r, g, b)); // той самий колір усім діодам планки
  bar.show();                                        // відправляємо кольори на планку
  digitalWrite(LED_PIN, extOn ? HIGH : LOW);         // звичайний червоний світлодіод: увімкнути або вимкнути
}                                                    // кінець setAllIndicatorsRgb

void updateAlertIndicators(AlertLevel lvl) {         // блимає індикаторами під час тривоги
  alertIndicatorsOn = true;                          // запам'ятовуємо, що індикатори зараз у руках тривожної логіки
  unsigned long now = millis();                      // поточний час
  if (now - lastAlertBlinkMs >= ALERT_BLINK_HALF_MS) { // пройшов півперіод блимання
    lastAlertBlinkMs = now;                          // запам'ятовуємо момент перемикання
    alertBlinkState = !alertBlinkState;              // перемикаємо стан на протилежний
  }                                                  // кінець перемикання
  if (!alertBlinkState) {                            // фаза "вимкнено"
    setAllIndicatorsRgb(0, 0, 0, false);             // гасимо все
    return;                                          // виходимо
  }                                                  // кінець фази "вимкнено"
  if (lvl == ALERT_RED) {                            // червона тривога
    setAllIndicatorsRgb(BAR_BRIGHTNESS, 0, 0, true); // червоний колір і червоний світлодіод
  } else {                                           // жовта тривога
    setAllIndicatorsRgb(BAR_BRIGHTNESS, BAR_BRIGHTNESS, 0, true); // жовтий колір і червоний світлодіод
  }                                                  // кінець вибору кольору
}                                                    // кінець updateAlertIndicators

// Гасить усі індикатори один раз після відбою тривоги (інакше звичайний червоний світлодіод міг лишитись ввімкненим)
void clearAlertIndicators() {                        // викликається, коли тривожний режим закінчився
  if (!alertIndicatorsOn) return;                    // якщо тривожні блимання не вмикались - нічого робити
  alertIndicatorsOn = false;                         // знімаємо прапорець, щоб гасити лише один раз
  alertBlinkState = false;                           // наступна тривога почнеться з чистого стану блимання
  setAllIndicatorsRgb(0, 0, 0, false);               // гасимо вбудований RGB, планку і зовнішній червоний світлодіод
}                                                    // кінець clearAlertIndicators

void startFiveRedBlinks() {                          // запускає серію з п'яти блимань від удару
  blinkingActive = true;                             // блимання почалось
  blinkHalfStepsLeft = 10;                           // 5 блимань = 10 напівперіодів
  blinkLedState = true;                              // починаємо з увімкненого стану
  lastBlinkToggleMs = millis();                      // запам'ятовуємо час перемикання
  setAllIndicatorsRgb(BAR_BRIGHTNESS, 0, 0, true);   // вмикаємо червоні індикатори
}                                                    // кінець startFiveRedBlinks

void updateFiveRedBlinks() {                         // веде блимання від удару без delay
  if (!blinkingActive) return;                       // якщо блимання немає - виходимо
  unsigned long now = millis();                      // поточний час
  if (now - lastBlinkToggleMs < BLINK_HALF_PERIOD_MS) return; // ще не час перемикати
  lastBlinkToggleMs = now;                           // запам'ятовуємо момент перемикання

  if (--blinkHalfStepsLeft <= 0) {                   // зменшуємо лічильник; якщо блимання скінчились
    blinkingActive = false;                          // вимикаємо режим блимання
    blinkLedState = false;                           // стан - вимкнено
    setAllIndicatorsRgb(0, 0, 0, false);             // гасимо всі індикатори
  } else {                                           // інакше продовжуємо
    blinkLedState = !blinkLedState;                  // перемикаємо стан на протилежний
    setAllIndicatorsRgb(blinkLedState ? BAR_BRIGHTNESS : 0, 0, 0, blinkLedState); // застосовуємо новий стан
  }                                                  // кінець розгалуження
}                                                    // кінець updateFiveRedBlinks

// ---------- Зумер ----------                       // розділ: звукові сигнали
struct Note { uint16_t freq; uint16_t ms; };         // один звук: частота (0 - тиша) і тривалість, мс
const Note SND_BOOT[]   = {{1000, 150}, {0, 100}, {2700, 150}}; // старт плати: перевірка, що зумер під'єднано
const Note SND_RED[]    = {{2000, 300}, {2700, 300}, {2000, 300}, {2700, 300}, {0, 300}}; // червона тривога: сирена з двох тонів
const Note SND_YELLOW[] = {{2300, 200}, {0, 200}, {2300, 200}, {0, 600}}; // жовта тривога: подвійні короткі сигнали
const Note SND_CLEAR[]  = {{2000, 1500}};            // відбій: один довгий рівний сигнал

// Мелодія від удару: {частота в Гц, тривалість у мс}, частота 0 - пауза. Ноти можна замінити на свої
#define N(f, ms) {f, (ms) * 3 / 4}, {0, (ms) / 4}    // уривчаста нота: 3/4 часу звук, 1/4 тиша
const Note SND_MELODY[] = {                          // мелодія, 4 с
  N(440, 500), N(440, 500), N(440, 500),             // ля, ля, ля
  N(349, 350), N(523, 150), N(440, 500),             // фа, до, ля
  N(349, 350), N(523, 150), N(440, 1000),            // фа, до, ля (довга)
};
#undef N
// Пісні з папки songs/: під час збірки scripts/songs.py робить із них songs.h
struct Song { const char* name; const Note* notes; size_t count; }; // назва, звуки та їхня кількість
#include "songs.h"                                   // SONGS і SONG_COUNT
size_t nextSong = 0;                                 // яку пісню запустить наступний удар
const Note* melodyNotes = nullptr;                   // мелодія, яку востаннє запустив удар

const Note* sndNotes = nullptr;                      // мелодія, що зараз грає (nullptr - тиша)
size_t sndCount = 0;                                 // скільки в ній звуків
size_t sndIndex = 0;                                 // який звук грає зараз
int sndRepeats = 0;                                  // скільки разів ще зіграти мелодію, разом із поточним
unsigned long sndNoteStartMs = 0;                    // коли почався поточний звук
unsigned long sndEndedMs = 0;                        // коли зумер замовк
AlertLevel announcedAlert = ALERT_NONE;              // про який рівень уже повідомили звуком

void buzzerBegin() {                                 // готує пін зумера (функції ШІМ різні в ядрах 2.x і 3.x)
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(BUZZER_PIN, 2000, 10);                  // ядро 3.x: канал обирається автоматично
#else
  ledcSetup(0, 2000, 10);                            // ядро 2.x: канал 0, 10 біт
  ledcAttachPin(BUZZER_PIN, 0);                      // під'єднуємо пін до каналу 0
#endif
}

void buzzerTone(uint32_t freq) {                     // вмикає звук заданої частоти, 0 - тиша
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWriteTone(BUZZER_PIN, freq);                   // ядро 3.x: звертаємось за номером піна
#else
  ledcWriteTone(0, freq);                            // ядро 2.x: звертаємось за номером каналу
#endif
}

void playSound(const Note* notes, size_t count, int repeats) { // починає мелодію (попередня переривається)
  sndNotes = notes;                                  // запам'ятовуємо мелодію
  sndCount = count;                                  // і її довжину
  sndIndex = 0;                                      // починаємо з першого звуку
  sndRepeats = repeats;                              // кількість повторів
  sndNoteStartMs = millis();                         // час початку звуку
  buzzerTone(notes[0].freq);                         // вмикаємо перший звук
}

template <size_t N>                                  // N - довжина мелодії, рахується автоматично
void playSound(const Note (&notes)[N], int repeats) { playSound(notes, N, repeats); } // те саме для масиву

void updateBuzzer() {                                // веде мелодію далі, не зупиняючи loop
  if (!sndNotes) return;                             // нічого не грає - виходимо
  unsigned long now = millis();                      // поточний час
  if (now - sndNoteStartMs < sndNotes[sndIndex].ms) return; // поточний звук ще не закінчився
  unsigned long noteEnd = sndNoteStartMs + sndNotes[sndIndex].ms; // коли він мав закінчитись
  if (++sndIndex >= sndCount) {                      // мелодія дійшла кінця
    sndIndex = 0;                                    // повертаємось на початок
    if (--sndRepeats <= 0) {                         // повторів більше немає
      sndNotes = nullptr;                            // мелодія закінчилась
      sndEndedMs = now;                              // запам'ятовуємо, коли замовкли
      buzzerTone(0);                                 // вимикаємо звук
      return;                                        // виходимо
    }
  }
  sndNoteStartMs = noteEnd;                          // рахуємо від кінця попереднього звуку, щоб темп не сповільнювався
  if (now - noteEnd > 60) sndNoteStartMs = now;      // плата надовго відволіклась: граємо звук повністю, а не пропускаємо
  buzzerTone(sndNotes[sndIndex].freq);               // вмикаємо його
}

void announceAlert(AlertLevel lvl) {                 // подає сигнал, коли рівень тривоги змінився
  if (lvl == announcedAlert) return;                 // про цей рівень уже повідомили
  // Стан міг зникнути через застарілі дані (немає зв'язку), а не через відбій: тоді мовчимо
  if (lvl == ALERT_NONE && cachedAlert != ALERT_NONE) return; // сервер відбою не підтверджував
  announcedAlert = lvl;                              // запам'ятовуємо новий рівень
  Serial.printf("Buzzer: alert level %d\n", (int)lvl); // повідомляємо в монітор
  if (lvl == ALERT_RED) playSound(SND_RED, 3);       // червона: 3 повтори, 4,5 секунди
  else if (lvl == ALERT_YELLOW) playSound(SND_YELLOW, 2); // жовта: 2 повтори, близько 2 секунд
  else playSound(SND_CLEAR, 1);                      // відбій
}

bool melodyPlaying() { return sndNotes && sndNotes == melodyNotes; } // чи грає зараз мелодія від удару

bool buzzerShaking() {                               // чи може сигнал тривоги зараз трясти датчик вібрації
  if (melodyPlaying()) return false;                 // під час мелодії удари потрібні, щоб її зупинити
  return sndNotes || (sndEndedMs > 0 && millis() - sndEndedMs < 200); // грає сигнал або звук щойно замовк
}

const unsigned long MELODY_GUARD_MS = 700;           // після удару стільки мс не реагуємо, щоб його відлуння не перемкнуло мелодію назад
unsigned long melodyToggledMs = 0;                   // коли мелодію востаннє запустили чи зупинили

void toggleMelody(unsigned long now) {               // удар: запускає мелодію або зупиняє її
  if (melodyPlaying()) {                             // мелодія грає - зупиняємо
    sndNotes = nullptr;                              // більше нічого не грає
    sndEndedMs = now;                                // запам'ятовуємо, коли замовкли
    buzzerTone(0);                                   // вимикаємо звук
    Serial.println("Buzzer: shock -> melody stop");  // повідомляємо в монітор
  } else if (activeAlert == ALERT_NONE) {            // під час тривоги мелодію не вмикаємо
    Song song = {"built-in", SND_MELODY, sizeof(SND_MELODY) / sizeof(SND_MELODY[0])}; // вбудована мелодія, якщо пісень немає
    if (SONG_COUNT > 0) {                            // є пісні з папки songs/
      song = SONGS[nextSong];                        // беремо чергову
      if (++nextSong >= SONG_COUNT) nextSong = 0;    // наступний запуск зіграє наступну, після останньої - знову першу
    }
    melodyNotes = song.notes;                        // запам'ятовуємо, що саме грає
    playSound(song.notes, song.count, 1);            // граємо один раз, далі зупиниться сама
    Serial.printf("Buzzer: shock -> melody start (%s)\n", song.name); // повідомляємо в монітор
  } else {                                           // триває тривога
    Serial.println("Buzzer: shock ignored, alert is active"); // пояснюємо в моніторі, чому тихо
    return;                                          // нічого не перемкнули
  }
  melodyToggledMs = now;                             // запам'ятовуємо момент перемикання
}

void checkShockSensor() {                            // перевіряє, чи був удар
  if (!shockFlag) return;                            // якщо прапорця немає - виходимо
  shockFlag = false;                                 // скидаємо прапорець
  if (buzzerShaking()) return;                       // це міг бути сам зумер, а не удар
  unsigned long now = millis();                      // поточний час
  if (now - lastShockMs < SHOCK_DEBOUNCE_MS) return; // занадто швидко після попереднього - ігноруємо
  if (melodyToggledMs > 0 && now - melodyToggledMs < MELODY_GUARD_MS) return; // це ще відлуння попереднього удару
  lastShockMs = now;                                 // запам'ятовуємо час удару
  toggleMelody(now);                                 // запускаємо або зупиняємо мелодію

  scatterDots(2.5f, 6.0f);                           // літера розлітається з великою швидкістю
  if (!blinkingActive) startFiveRedBlinks();         // якщо блимання ще немає - запускаємо
}                                                    // кінець checkShockSensor

// ---------- Рандомна хвиля (без спалаху на 4-5 діодах) ---------- // розділ: логіка хвиль на планці
void newWaveColor() {                                // міняє колір хвилі
  barHue += (uint16_t)random(65536 / 6, 65536 * 5 / 6); // зсуваємо відтінок мінімум на 1/6 кола, щоб колір помітно змінився
}                                                    // кінець newWaveColor

float tailLevel(float dist) {                        // яскравість діода за відстанню до центра хвилі (0..1)
  if (dist >= tailRadius) return 0.0f;               // за межами хвоста - темно
  float n = 1.0f - dist / tailRadius;                // 1 у центрі хвилі, 0 на краю хвоста
  return n * n;                                      // квадрат дає м'який спад яскравості
}                                                    // кінець tailLevel

void startRandomWave(unsigned long now) {            // запускає нову хвилю з випадковими параметрами
  newWaveColor();                                    // новий колір
  if (mode == DRIFT && millis() - lastScatterMs >= DRIFT_MIN_MS) formPhrase(); // якщо крапки вже налітались - збираємо речення

  wavePattern = (WavePattern)random(0, 4);           // випадковий вид хвилі (одна з чотирьох)
  tailRadius = frand(1.7f, 3.1f);                    // випадкова довжина хвоста
  waveSpeed = frand(0.055f, 0.14f);                  // випадкова швидкість

  switch (wavePattern) {                             // початкові позиції залежать від виду хвилі
    case WAVE_LEFT_TO_RIGHT:                         // зліва направо
      waveA = -tailRadius;                           // стартуємо за лівим краєм планки
      waveB = -tailRadius;                           // друга хвиля не використовується
      break;                                         // кінець варіанту
    case WAVE_RIGHT_TO_LEFT:                         // справа наліво
      waveA = (BAR_COUNT - 1) + tailRadius;          // стартуємо за правим краєм планки
      waveB = (BAR_COUNT - 1) + tailRadius;          // друга хвиля не використовується
      break;                                         // кінець варіанту
    case WAVE_SPLIT_FROM_POINT:                      // від точки в обидва боки
      waveOrigin = frand(0.0f, (float)(BAR_COUNT - 1)); // випадкова точка старту
      waveA = waveOrigin;                            // перша хвиля стартує з точки
      waveB = waveOrigin;                            // друга теж
      break;                                         // кінець варіанту
    case WAVE_CONVERGE_TO_CENTER:                    // з країв до середини
      waveA = -tailRadius;                           // перша хвиля - за лівим краєм
      waveB = (BAR_COUNT - 1) + tailRadius;          // друга хвиля - за правим краєм
      break;                                         // кінець варіанту
  }                                                  // кінець switch

  stripPhase = STRIP_WAVE;                           // переходимо до фази руху хвилі
  phaseStartMs = now;                                // запам'ятовуємо початок фази
}                                                    // кінець startRandomWave

void updateFlowingStrip() {                          // рухає хвилю і малює стрічку
  if (blinkingActive) return;                        // під час блимання від удару стрічкою керує інша логіка
  unsigned long now = millis();                      // поточний час
  if (now - lastFlowMs < FLOW_STEP_MS) return;       // оновлюємо не частіше, ніж раз на 16 мс
  lastFlowMs = now;                                  // запам'ятовуємо момент оновлення

  if (!rgbIsOff) {                                   // якщо вбудований RGB ще світиться
    strip.setPixelColor(0, 0);                       // вимикаємо його
    strip.show();                                    // відправляємо на RGB
    rgbIsOff = true;                                 // запам'ятовуємо, що він вимкнений
  }                                                  // кінець блоку RGB

  float br[BAR_COUNT] = {0};                         // яскравість кожного діода в цьому кроці (спочатку все темно)

  if (stripPhase == STRIP_PAUSE) {                   // фаза паузи
    if (now - phaseStartMs >= currentPauseMs) {      // пауза закінчилась
      startRandomWave(now);                          // запускаємо нову хвилю
    }                                                // кінець перевірки паузи
  } else {                                           // фаза руху хвилі
    bool finished = false;                           // чи хвиля закінчила рух
    switch (wavePattern) {                           // логіка залежить від виду хвилі
      case WAVE_LEFT_TO_RIGHT:                       // зліва направо
        for (int i = 0; i < BAR_COUNT; i++) {        // для кожного діода
          br[i] = tailLevel(fabsf(i - waveA)) * BAR_BRIGHTNESS; // яскравість за відстанню до хвилі
        }                                            // кінець циклу
        waveA += waveSpeed;                          // зсуваємо хвилю вправо
        finished = (waveA > (BAR_COUNT - 1) + tailRadius); // закінчила, коли хвіст зійшов за правий край
        break;                                       // кінець варіанту

      case WAVE_RIGHT_TO_LEFT:                       // справа наліво
        for (int i = 0; i < BAR_COUNT; i++) {        // для кожного діода
          br[i] = tailLevel(fabsf(i - waveA)) * BAR_BRIGHTNESS; // яскравість за відстанню до хвилі
        }                                            // кінець циклу
        waveA -= waveSpeed;                          // зсуваємо хвилю вліво
        finished = (waveA < -tailRadius);            // закінчила, коли хвіст зійшов за лівий край
        break;                                       // кінець варіанту

      case WAVE_SPLIT_FROM_POINT:                    // від точки в обидва боки
        for (int i = 0; i < BAR_COUNT; i++) {        // для кожного діода
          float lvl = fmaxf(tailLevel(fabsf(i - waveA)), tailLevel(fabsf(i - waveB))); // беремо яскравішу з двох хвиль
          br[i] = lvl * BAR_BRIGHTNESS;              // переводимо рівень у яскравість
        }                                            // кінець циклу
        waveA -= waveSpeed;                          // перша хвиля йде вліво
        waveB += waveSpeed;                          // друга хвиля йде вправо
        finished = (waveA < -tailRadius && waveB > (BAR_COUNT - 1) + tailRadius); // закінчили, коли обидві зійшли з планки
        break;                                       // кінець варіанту

      case WAVE_CONVERGE_TO_CENTER: {                // з країв до середини
        float center = (BAR_COUNT - 1) / 2.0f;       // середина планки
        for (int i = 0; i < BAR_COUNT; i++) {        // для кожного діода
          float lvl = fmaxf(tailLevel(fabsf(i - waveA)), tailLevel(fabsf(i - waveB))); // беремо яскравішу з двох хвиль
          br[i] = lvl * BAR_BRIGHTNESS;              // переводимо рівень у яскравість
        }                                            // кінець циклу
        waveA += waveSpeed;                          // ліва хвиля йде до центра
        waveB -= waveSpeed;                          // права хвиля йде до центра
        finished = (waveA >= center + tailRadius && waveB <= center - tailRadius); // закінчили, коли обидві пройшли центр
        break;                                       // кінець варіанту
      }                                              // кінець блоку варіанту
    }                                                // кінець switch

    if (finished) {                                  // хвиля закінчилась
      stripPhase = STRIP_PAUSE;                      // переходимо в паузу
      phaseStartMs = now;                            // запам'ятовуємо початок паузи
      currentPauseMs = (unsigned long)random(150, 550); // випадкова тривалість паузи
    }                                                // кінець блоку завершення
  }                                                  // кінець розгалуження фаз

  for (int i = 0; i < BAR_COUNT; i++) {              // відправляємо яскравості на діоди
    bar.setPixelColor(i, Adafruit_NeoPixel::ColorHSV(barHue, 255, (uint8_t)(br[i] + 0.5f))); // колір хвилі з потрібною яскравістю
  }                                                  // кінець циклу
  bar.show();                                        // виводимо кадр на планку
}                                                    // кінець updateFlowingStrip

void setup() {                                       // виконується один раз при старті плати
  Serial.begin(115200);                              // запускаємо монітор порту на швидкості 115200
  randomSeed(esp_random());                          // ініціалізуємо генератор випадкових чисел апаратним шумом
  barHue = random(0, 65536);                         // початковий випадковий колір хвилі
  loadAlertCache();                                  // читаємо збережений стан тривоги з флеш

  pinMode(LED_PIN, OUTPUT);                          // пін червоного світлодіода - вихід
  digitalWrite(LED_PIN, LOW);                        // на старті світлодіод вимкнений

  buzzerBegin();                                     // готуємо зумер

  strip.begin(); strip.clear(); strip.show();        // запускаємо, очищаємо й застосовуємо вбудований RGB
  bar.begin();   bar.clear();   bar.show();          // те саме для планки

  Wire.begin(I2C_SDA, I2C_SCL);                      // запускаємо I2C на пінах 8 і 9
  u8g2.setBusClock(800000);                          // швидкість I2C 800 кГц (якщо сміття на екрані - 400000)
  u8g2.begin();                                      // запускаємо екран
  buildPhraseTargets();                              // один раз рахуємо, де кожна крапка стоїть у реченні
  initDots();                                        // розкидаємо крапки по екрану
  renderDots();                                      // малюємо перший кадр

  pinMode(SHOCK_PIN, INPUT_PULLUP);                  // пін датчика - вхід із підтяжкою до плюса
  attachInterrupt(digitalPinToInterrupt(SHOCK_PIN), onShock, FALLING); // переривання при замиканні датчика на землю

  WiFi.onEvent(onWiFiEvent);                         // підписуємось на події Wi-Fi
  startWiFiConnect(millis());                        // починаємо підключення до Wi-Fi
  xTaskCreatePinnedToCore(alertsTask, "alertsTask", 8192, nullptr, 1, nullptr, 0); // запускаємо фоновий потік запитів на ядрі 0 зі стеком 8 КБ
  Serial.printf("Buzzer: GPIO %d, boot sound\n", BUZZER_PIN); // повідомляємо в монітор
  playSound(SND_BOOT, 1);                            // короткий сигнал старту, коли вся довга підготовка вже позаду
}                                                    // кінець setup

// ---------- Святкування Нового Року ----------     // розділ: музика і блиск, коли відлік дійшов нуля
const unsigned long NY_SPARKLE_MS = 60000;           // скільки блищати щонайменше, мс (якщо музика довша - до її кінця)
const unsigned long NY_LATE_MS = 10UL * 60UL * 1000UL; // якщо опівночі тривога, чекаємо її кінця до 10 хв
bool nyCelebrating = false;                          // чи йде зараз святкування
bool nyPending = false;                              // Новий Рік настав, але святкування ще не почалось
unsigned long nyPendingMs = 0;                       // коли настав
unsigned long nyStartMs = 0;                         // коли почалось святкування
long prevToNewYear = -1;                             // попереднє значення відліку
uint8_t sparkLevel[BAR_COUNT] = {0};                 // яскравість кожної іскри
uint16_t sparkHue[BAR_COUNT] = {0};                  // колір кожної іскри
unsigned long lastSparkMs = 0;                       // коли востаннє оновлювали іскри

void startCelebration() {                            // запускає музику і блиск
  Song song = NEW_YEAR_SONG;                         // пісня з songs/newyear/
  if (song.count == 0) song = {"built-in", SND_MELODY, sizeof(SND_MELODY) / sizeof(SND_MELODY[0])}; // пісні немає - вбудована
  melodyNotes = song.notes;                          // удар зможе зупинити музику
  playSound(song.notes, song.count, 2);              // граємо двічі
  melodyToggledMs = millis();                        // і не реагуємо на удар першу мить
  nyCelebrating = true;                              // блищимо
  nyStartMs = millis();                              // час початку
  Serial.printf("New Year: celebration (%s)\n", song.name); // повідомляємо в монітор
}

void updateCelebration(AlertLevel alert) {           // вирішує, коли почати і коли закінчити
  unsigned long now = millis();                      // поточний час
  long toNy = secondsToNewYear();                    // скільки лишилось
  if (prevToNewYear > 0 && toNy == 0) { nyPending = true; nyPendingMs = now; } // відлік щойно дійшов нуля (після перезапуску пізніше не спрацює)
  prevToNewYear = toNy;                              // запам'ятовуємо для наступного разу
  if (Serial.available() && Serial.read() == 'n') { nyPending = true; nyPendingMs = now; } // перевірка: літера n у моніторі порту

  if (nyPending && now - nyPendingMs > NY_LATE_MS) nyPending = false; // тривога затягнулась - уже не святкуємо
  bool signalPlaying = sndNotes && !melodyPlaying(); // чи звучить сигнал тривоги, відбою або старту
  if (nyPending && alert == ALERT_NONE && !signalPlaying) { // ніщо не заважає
    nyPending = false;                               // починаємо лише один раз
    startCelebration();                              // музика і блиск
  }
  if (nyCelebrating && now - nyStartMs >= NY_SPARKLE_MS && !melodyPlaying()) nyCelebrating = false; // час минув і музика стихла
}

void updateSparkle() {                               // яскраві випадкові іскри на планці з 8 діодів
  if (blinkingActive) return;                        // під час блимання від удару планкою керує інша логіка
  unsigned long now = millis();                      // поточний час
  if (now - lastSparkMs < 40) return;                // 25 оновлень на секунду
  lastSparkMs = now;                                 // запам'ятовуємо момент
  for (int i = 0; i < BAR_COUNT; i++) {              // для кожного діода
    sparkLevel[i] = sparkLevel[i] * 3 / 4;           // стара іскра швидко згасає
    if (random(100) < 14) {                          // випадково спалахує нова
      sparkLevel[i] = 255;                           // на повну яскравість
      sparkHue[i] = random(0, 65536);                // випадковим кольором
    }
    bar.setPixelColor(i, Adafruit_NeoPixel::ColorHSV(sparkHue[i], 255, sparkLevel[i])); // колір діода
  }
  bar.show();                                        // виводимо на планку
}

void loop() {                                        // виконується безперервно після setup
  updateWiFi();                                      // стежимо за Wi-Fi і перепідключаємось при потребі
  checkShockSensor();                                // перевіряємо вібрацію

  char sinceBuf[40] = {0};                           // буфер для часу початку тривоги
  bool rateLimit429 = false;                         // стан 429 (екран прибрано, значення лишається для логіки)
  unsigned long nextMs = 0;                          // час наступного запиту (на екрані не показується)
  AlertLevel alert = getAlertState(sinceBuf, sizeof(sinceBuf), &rateLimit429, &nextMs); // читаємо стан тривоги з фонового потоку

  announceAlert(alert);                              // сигнал, якщо тривога почалась, змінилась або скінчилась
  updateCelebration(alert);                          // Новий Рік: музика і блиск (після сигналів, щоб відбій її не перебив)
  updateBuzzer();                                    // ведемо мелодію зумера

  uint32_t wifiDrops = 0;                            // кількість розривів Wi-Fi
  uint8_t wifiReason = 0;                            // причина останнього розриву
  unsigned long lastDropMs = 0;                      // час останнього розриву (тут не використовується)
  getWifiStats(&wifiDrops, &wifiReason, &lastDropMs); // читаємо статистику Wi-Fi
  bool wifiConnected = (WiFi.status() == WL_CONNECTED); // чи є зараз Wi-Fi

  if (alert != ALERT_NONE && !blinkingActive) {      // режим 1: діє тривога
    updateAlertIndicators(alert);                    // блимаємо індикаторами
    unsigned long now = millis();                    // поточний час
    if (now - lastFrameMs >= 200) {                  // екран тривоги оновлюємо раз на 200 мс
      lastFrameMs = now;                             // запам'ятовуємо час кадру
      renderAlertScreen(alert, sinceBuf);            // малюємо екран тривоги
    }                                                // кінець блоку кадру
  } else if (!wifiConnected && !blinkingActive && !nyCelebrating) { // режим 2: немає Wi-Fi (святкуванню він не потрібен)
    clearAlertIndicators();                          // тривоги немає: гасимо тривожні індикатори
    if (!rgbIsOff) {                                 // якщо вбудований RGB ще світиться
      setAllIndicatorsRgb(0, 0, 0, false);           // гасимо всі індикатори
    }                                                // кінець блоку гасіння
    unsigned long now = millis();                    // поточний час
    if (now - lastFrameMs >= 300) {                  // екран Wi-Fi оновлюємо раз на 300 мс
      lastFrameMs = now;                             // запам'ятовуємо час кадру
      renderWiFiOfflineScreen(wifiDrops, wifiReason); // малюємо екран "Wi-Fi: OFF"
    }                                                // кінець блоку кадру
  } else {                                           // режим 3: звичайна робота (речення з крапок і хвилі)
    if (!blinkingActive) clearAlertIndicators();     // після відбою тривоги гасимо індикатори перед звичайною анімацією
    updateFiveRedBlinks();                           // ведемо блимання від удару, якщо воно триває
    if (nyCelebrating) updateSparkle();              // Новий Рік: іскри на планці
    else updateFlowingStrip();                       // інакше рухаємо хвилю на планці
    unsigned long now = millis();                    // поточний час
    long toNy = secondsToNewYear();                  // скільки лишилось до Нового Року
    bool nyReached = (toNy == 0);                    // чи Новий Рік уже настав
    if (now - lastFrameMs >= (nyReached ? FRAME_MS : 200)) { // анімація - кожен кадр, відлік - раз на 200 мс
      lastFrameMs = now;                             // запам'ятовуємо час кадру
      if (nyReached) renderDots();                   // Новий Рік настав: анімація HAPPY NEW YEAR
      else renderCountdownScreen(toNy);              // ще ні: зворотний відлік
    }                                                // кінець блоку кадру
  }                                                  // кінець вибору режиму
  delay(1);                                          // коротка пауза, щоб не навантажувати процесор
}                                                    // кінець loop
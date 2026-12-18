// ============================================================
// ESP32 INTERNET RADIO
// ESP32-S3 Pico
// PCM5100 + 16x2 I2C LCD + Rotary Encoder
//
// Arduino IDE: Tools > PSRAM must be set to "QSPI PSRAM"
//
// WiFi logic:
//   1. Up to 3 WiFi networks (slots 1, 2, 3) are saved in flash.
//   2. At power-up the radio connects to the strongest saved
//      network that is in range.
//   3. If none connects, the on-device WiFi setup starts.
//   4. Holding the encoder button at power-up forces the setup.
//   5. In the setup, after choosing a network you choose which
//      slot it goes in (overwriting what is there), then type
//      its password on LCD line 2.
//   6. WiFi power saving is switched off (smoother streaming)
//      and a lost WiFi connection is restored automatically.
//
// Audio:
//   audio.loop() and every audio.connecttohost() call run in
//   their own FreeRTOS task. The LCD, the encoder and the
//   button (in loop()) can no longer delay the audio stream.
//   loop() only sends a "play station N" request to the task.
//
// Now playing:
//   Artist and song title scroll on LCD line 2 when the
//   station sends them.
// ============================================================

#include "Arduino.h"
#include "WiFi.h"
#include "Audio.h"
#include <vector>
#include <atomic>

// LCD library
#include <LiquidCrystal_I2C.h>

// Rotary encoder library
#include "AiEsp32RotaryEncoder.h"

// ESP32 Preferences - saves last station and WiFi in flash
#include <Preferences.h>


// ============================================================
// PCM5100 AUDIO CONNECTIONS
// ============================================================

#define I2S_BCLK  36
#define I2S_DOUT  37
#define I2S_LRC   38


// ============================================================
// LCD CONNECTIONS
// ============================================================

#define LCD_SDA       8
#define LCD_SCL       9
#define LCD_ADDRESS   0x27

// I2C speed. 400000 is faster; if the LCD shows garbage or
// stays blank, change it to 200000 or 100000.
#define LCD_I2C_CLOCK 400000

LiquidCrystal_I2C lcd(
  LCD_ADDRESS,
  16,
  2
);


// ============================================================
// ROTARY ENCODER CONNECTIONS
// ============================================================

#define ROTARY_ENCODER_A_PIN       10
#define ROTARY_ENCODER_B_PIN       11
#define ROTARY_ENCODER_BUTTON_PIN  12

#define ROTARY_ENCODER_VCC_PIN     -1

// Your encoder works correctly with 2
#define ROTARY_ENCODER_STEPS       2


// ============================================================
// AUDIO VOLUME
// ============================================================

// Fixed internal volume.
// External amplifier will control listening volume.
#define RADIO_VOLUME 20


// ============================================================
// AUDIO TASK
// ============================================================

// Stack size in bytes. HTTPS (TLS) needs a lot, do not go low.
#define AUDIO_TASK_STACK     12288

// Higher number = higher priority. loop() runs at priority 1.
#define AUDIO_TASK_PRIORITY  2

// Core for the audio task. The Arduino loop() runs on core 1,
// the WiFi stack on core 0. If you get stutter, try the
// other core (0 <-> 1).
#define AUDIO_TASK_CORE      1        // Try 0 or 1

// 1 = if a stream is not running for STREAM_RETRY_MS,
// reconnect it automatically.
// If the sketch will not compile (audio.isRunning missing),
// set this to 0.
#define STREAM_WATCHDOG      1
#define STREAM_RETRY_MS      20000

// How often the WiFi connection is checked (milliseconds)
#define WIFI_CHECK_MS        5000

// 1 = print free memory to the Serial Monitor every 10 s
#define MEMORY_DEBUG         0


// ============================================================
// STATION PREVIEW TIMEOUT
// ============================================================

#define STATION_TIMEOUT 5000


// ============================================================
// LCD SCROLLING
// ============================================================

// Time between each scroll movement
#define SCROLL_INTERVAL 550

// Pause before a long station name starts scrolling
#define SCROLL_START_PAUSE 0

// Blank character spaces between repetitions.
// 0 = the end of the name runs straight into the start.
// Set to 2 or 3 if you want a small visual separator.
#define SCROLL_GAP 10


// ============================================================
// NOW PLAYING (ARTIST + SONG TITLE ON LCD LINE 2)
// ============================================================

// Spaces between the artist and the song title
#define NOWPLAYING_ARTIST_TITLE_GAP  3

// Spaces between the end of the text and it starting again
#define NOWPLAYING_LOOP_GAP          5

// Time between each scroll movement (milliseconds)
#define NOWPLAYING_SCROLL_INTERVAL   400

// Longest title kept (characters). Longer ones are cut.
#define TITLE_BUFFER_SIZE            160

// Which ESP32-audioI2S library version is installed?
//   1 = newer library (3.4 and later, including 4.x)
//   0 = older library (uses audio_showstreamtitle)
// If the sketch will not compile with 1, change it to 0.
#define AUDIO_LIBRARY_NEW_STYLE      1

// 1 = print every message from the Audio library to the
// Serial Monitor (useful to see whether a station sends a title)
#define AUDIO_DEBUG                  0


// ============================================================
// WIFI SETTINGS
// ============================================================

// Time allowed for each connection attempt (milliseconds)
#define WIFI_CONNECT_TIMEOUT   15000

// Button held longer than this = "long press" (milliseconds)
#define LONG_PRESS_MS          1000

// WPA/WPA2 passwords must be at least 8 characters
#define MIN_PASSWORD_LENGTH    8
#define MAX_PASSWORD_LENGTH    63

// Character shown for "backspace" while typing a password.
// On most 1602 LCDs 0x7F is a left arrow.
#define BACKSPACE_CHAR         ((char)0x7F)

// Maximum number of networks listed in the setup screen
#define MAX_NETWORKS           20


// ============================================================
// SAVED WIFI SLOTS
// ============================================================

// Number of WiFi networks that can be saved in flash
#define WIFI_SLOTS  3


// ============================================================
// PASSWORD CHARACTER SET
// ============================================================

// Entry 0 = backspace, entries 1.. = characters below
const char PASSWORD_CHARS[] =
  "abcdefghijklmnopqrstuvwxyz"
  "0123456789"
  "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
  "!@#$%^&*()-_=+[]{};:'\",.<>/?\\|`~ ";

// Number of characters + 1 for the backspace entry
const int PASSWORD_ENTRIES = sizeof(PASSWORD_CHARS);


// ============================================================
// SCROLL VARIABLES
// ============================================================

String scrollText = "";

int scrollPosition = 0;

bool scrolling = false;

bool scrollWaiting = false;

unsigned long scrollTimer = 0;


// ============================================================
// OBJECTS
// ============================================================

Audio audio;

AiEsp32RotaryEncoder rotaryEncoder(
  ROTARY_ENCODER_A_PIN,
  ROTARY_ENCODER_B_PIN,
  ROTARY_ENCODER_BUTTON_PIN,
  ROTARY_ENCODER_VCC_PIN,
  ROTARY_ENCODER_STEPS
);

Preferences preferences;


// ============================================================
// RADIO STATIONS
// ============================================================

typedef struct
{
  const char *url;
  const char *name;

} Station;


// ============================================================
// STATION LIST
// ============================================================

Station stations[] =
{

{"http://anton.antfarm.co.za:8000/Bosveld","1 Bosveld Stereo"},
{"https://zas4-5-7.ndx.co.za:8038/stream","2 Houtstok FM"},
{"https://c42.radioboss.fm:8073/stream","3 Befonk in Stereo"},
{"https://s2.radio.co/sb76bb91e2/listen","4 Vaal Stereo"},
{"http://de2.streamingpulse.com:8048/stream.mp3","5 Waterberg Stereo FM"},
{"https://zas3.ndx.co.za:8002/stream","6 Lekker FM"},
{"https://edge.iono.fm/xice/330_medium.aac","7 Groot FM"},
{"https://kudu.fm/hls/radio.m3u8","8 Kudu FM"},
{"https://bokradio.highquality.radiostream.co.za/","9 Bok Radio"},
{"https://maggie.torontocast.com:8014/24Kbps ","10 Impala Radio"},
{"https://zas2.ndx.co.za:8046/stream","11 Radio Laeveld"},
{"https://c32.radioboss.fm:8899/stream","12 Radio Daspoort"},
{"http://adhocstreaming.co.za:8000/LuisterFM","13 Luister FM"},
{"https://edge.iono.fm/xice/362_medium.aac","14 Pretoria FM"},
{"https://stream.radio.co/s7adaa782c/listen","15 Radio Orania"},
{"https://s3.radio.co/s170af14fc/listen","16 Radio Suid Afrika"},
{"http://cast3.my-control-panel.com/proxy/overvaalstereo/stream","17 Overvaal Stereo"},
{"https://zas3.ndx.co.za:8034/stream","18 Radio Namakwaland"},
{"https://zas7.ndx.co.za:8040/stream","19 Radio Overberg"},
{"https://iceant.eclipse-streaming.co.za/VCR","20 VCR 90.6 FM Stereo"},
{"https://springbokradio.xyz:8443/main","21 Springbok Radio"},
{"https://edge.iono.fm/xice/88_low.mp3","22 Kosmos Stereo"},
{"https://fm.radioeendrag.com/8016/stream.mp3","23 Radio Eendrag"},
{"https://zas3.ndx.co.za:8040/stream","24 Kanaal 7"},
{"https://stream.rcast.net/68455","25 Koepel Stereo"},
{"https://iceant.eclipse-streaming.co.za/SFM","26 SFM"},
{"https://edge.iono.fm/xice/116_medium.mp3","27 Paarl 96.7 FM"},
{"https://stream.radiojar.com/pm9ehnq2v8quv","28 Treffers Radio"},
{"https://uslradio.net/8042/stream","29 AWR Afrikaans"},
{"https://s22.myradiostream.com/16060/listen.mp3","30 Padlangs Huistoe XM"},
{"https://my.fmstereo.co.za/8016/stream","31 FM Stereo"},
{"https://uslradio.net:8008/stream","32 Ramkat Radio"},
{"https://edge.iono.fm/xice/54_low.aac","33 Algoa FM"},
{"https://edge.iono.fm/xice/ofm_live_low.aac","34 OFM Oranje FM"},
{"http://zas2.ndx.co.za:8164/stream","35 Caledon FM"},
{"https://zas1.ndx.co.za:8140/stream","36 Gateway Radio"},
{"https://edge.iono.fm/xice/165_medium.aac","37 88 FM Ballito"},
{"https://edge.iono.fm/xice/252_medium.aac","38 Radio KC"},
{"https://edge.iono.fm/xice/212_medium.mp3","39 Smile 90.4 FM"},
{"https://live.ecr.co.za/ecrlow.aac","40 East Coast Radio"},
{"https://stream.zeno.fm/otvmaw0ugoatv","41 Quickgetaways FM"},
{"https://zas7.ndx.co.za:8044/stream ","42 Perron FM"},
{"https://edge.iono.fm/xice/122_medium.mp3","43 Radio Rosestad"},
{"https://ukwesta.streaming.broadcast.radio/lmradio","44 LM Radio"},
{"https://stream.zeno.fm/lnwzymabtd3vv","45 Mix 93.8"},
{"https://stream.zeno.fm/pmvcyumpv98uv","46 Barradio"},
{"https://edge.iono.fm/xice/57_medium.mp3","47 HOT 102.7 FM"},
{"https://edge.iono.fm/xice/306_medium.aac","48 Hot FM - Club"},
{"https://edge.iono.fm/xice/304_medium.aac","49 Hot FM - Easy"},
{"https://edge.iono.fm/xice/303_medium.aac","50 Hot FM - Rock"},
{"https://edge.iono.fm/xice/305_high.aac ","51 Hot FM - Funk"},
{"https://25453.live.streamtheworld.com/RSG.mp3","52 RSG Radio Sonder Grense"},
{"https://live.jacarandafm.com/jacarandahigh.mp3","53 Jacaranda 94,2 FM"}



};


// ============================================================
// NUMBER OF STATIONS
// ============================================================

const int NUMBER_OF_STATIONS =
  sizeof(stations) / sizeof(stations[0]);


// ============================================================
// STATION VARIABLES
// ============================================================

// Currently playing station
int currentStation = 0;

// Station currently being previewed
int previewStation = 0;


// ============================================================
// PREVIEW TIMER
// ============================================================

unsigned long lastEncoderActivity = 0;

bool previewActive = false;


// ============================================================
// ROTARY ENCODER INTERRUPT
// ============================================================

void IRAM_ATTR readEncoderISR()
{
  rotaryEncoder.readEncoder_ISR();
}


// ============================================================
// NOW PLAYING FUNCTIONS
// ============================================================

String nowPlayingText = "";

int nowPlayingPosition = 0;

unsigned long nowPlayingTimer = 0;

// Title received from the Audio library, waiting to be shown.
//
// The Audio library calls the callback from the audio task,
// while loop() reads the title. A fixed buffer protected by
// a spinlock keeps the two from clashing (a String is NOT
// safe to share between tasks).
// The LCD is only touched from loop(), never from the callback.
char pendingTitle[TITLE_BUFFER_SIZE];

volatile bool titlePending = false;

portMUX_TYPE titleMux = portMUX_INITIALIZER_UNLOCKED;


// Converts UTF-8 text to plain characters the 1602 LCD can show
String cleanForLCD(const char *in)
{
  // Latin-1 letters U+00C0..U+00FF mapped to plain ASCII
  static const char latin1Map[] =
    "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTs"
    "aaaaaaaceeeeiiiidnooooo/ouuuuyty";

  String out = "";

  for (int i = 0; in[i] != '\0'; i++)
  {
    uint8_t c = (uint8_t)in[i];

    if (c < 0x80)
    {
      if (c >= 32)
      {
        out += (char)c;
      }
    }
    else if (c == 0xC3 && in[i + 1] != '\0')
    {
      uint8_t d = (uint8_t)in[i + 1];

      if (d >= 0x80 && d <= 0xBF)
      {
        out += latin1Map[d - 0x80];
      }

      i++;
    }
    else if (
      c == 0xE2 &&
      (uint8_t)in[i + 1] == 0x80 &&
      in[i + 2] != '\0'
    )
    {
      uint8_t d = (uint8_t)in[i + 2];

      if (d == 0x98 || d == 0x99)      out += '\'';
      else if (d == 0x9C || d == 0x9D) out += '"';
      else if (d == 0x93 || d == 0x94) out += '-';

      i += 2;
    }
    // any other special bytes are skipped
  }

  return out;
}


// Draws the 16 visible characters of line 2
void drawNowPlayingLine()
{
  int len = nowPlayingText.length();
  int cycle = len + NOWPLAYING_LOOP_GAP;

  lcd.setCursor(0, 1);

  for (int i = 0; i < 16; i++)
  {
    if (len <= 16)
    {
      lcd.print(i < len ? nowPlayingText[i] : ' ');
    }
    else
    {
      int idx = (nowPlayingPosition + i) % cycle;

      lcd.print(idx < len ? nowPlayingText[idx] : ' ');
    }
  }
}


void restartNowPlayingDisplay()
{
  nowPlayingPosition = 0;

  nowPlayingTimer = millis();

  drawNowPlayingLine();
}


// Forget a title that is waiting to be shown (safe from any task)
void dropPendingTitle()
{
  portENTER_CRITICAL(&titleMux);

  titlePending = false;

  portEXIT_CRITICAL(&titleMux);
}


void clearNowPlaying()
{
  nowPlayingText = "";

  dropPendingTitle();
}


void setNowPlaying(const char *info)
{
  String text = cleanForLCD(info);

  text.trim();

  // "Artist - Title"  ->  "Artist<gap>Title"
  int dash = text.indexOf(" - ");

  if (dash >= 0)
  {
    String gap = "";

    for (int i = 0; i < NOWPLAYING_ARTIST_TITLE_GAP; i++)
    {
      gap += ' ';
    }

    text = text.substring(0, dash) + gap + text.substring(dash + 3);
  }

  // Same song again: don't restart the scroll
  if (text == nowPlayingText)
  {
    return;
  }

  nowPlayingText = text;

  Serial.print("Now playing: ");
  Serial.println(nowPlayingText);

  // While browsing stations, line 2 shows the preview instead.
  // It is redrawn when the preview ends.
  if (!previewActive)
  {
    restartNowPlayingDisplay();
  }
}


void updateNowPlayingScroll()
{
  int len = nowPlayingText.length();

  // Short text stays still
  if (len <= 16)
  {
    return;
  }

  if (millis() - nowPlayingTimer < NOWPLAYING_SCROLL_INTERVAL)
  {
    return;
  }

  nowPlayingTimer = millis();

  nowPlayingPosition =
    (nowPlayingPosition + 1) % (len + NOWPLAYING_LOOP_GAP);

  drawNowPlayingLine();
}


// Called from the Audio library callback (audio task):
// just copy the title into the buffer, nothing else.
void queueNowPlaying(const char *info)
{
  if (info == nullptr)
  {
    return;
  }

  portENTER_CRITICAL(&titleMux);

  strncpy(pendingTitle, info, TITLE_BUFFER_SIZE - 1);

  pendingTitle[TITLE_BUFFER_SIZE - 1] = '\0';

  titlePending = true;

  portEXIT_CRITICAL(&titleMux);
}


// Called from loop(): show a title that has arrived
void processNowPlayingQueue()
{
  if (!titlePending)
  {
    return;
  }

  char local[TITLE_BUFFER_SIZE];

  portENTER_CRITICAL(&titleMux);

  memcpy(local, pendingTitle, TITLE_BUFFER_SIZE);

  titlePending = false;

  portEXIT_CRITICAL(&titleMux);

  setNowPlaying(local);
}


#if AUDIO_LIBRARY_NEW_STYLE

// Newer library: one callback for every kind of message
void onAudioEvent(Audio::msg_t m)
{
#if AUDIO_DEBUG
  Serial.print("[audio ");
  Serial.print(m.s ? m.s : "?");
  Serial.print("] ");
  Serial.println(m.msg ? m.msg : "");
#endif

  if (m.e == Audio::evt_streamtitle)
  {
    queueNowPlaying(m.msg);
  }
}

#else

// Older library: called when the station sends a song title
void audio_showstreamtitle(const char *info)
{
  queueNowPlaying(info);
}

#endif


// ============================================================
// PRINT LCD LINE
// ============================================================

void printLCDLine(
  int row,
  const char *text
)
{
  lcd.setCursor(0, row);

  // Clear complete line
  lcd.print("                ");

  lcd.setCursor(0, row);

  // Print maximum 16 characters
  for (
    int i = 0;
    i < 16 && text[i] != '\0';
    i++
  )
  {
    lcd.print(text[i]);
  }
}


// ============================================================
// DISPLAY CURRENT STATION
// ============================================================

void displayCurrentStation()
{
  scrollText =
    stations[currentStation].name;

  scrollPosition = 0;

  // ----------------------------------------------------------
  // Short station name
  // ----------------------------------------------------------

  if (scrollText.length() <= 16)
  {
    scrolling = false;
    scrollWaiting = false;

    lcd.setCursor(0, 0);

    lcd.print("                ");

    lcd.setCursor(0, 0);

    lcd.print(scrollText);
  }

  // ----------------------------------------------------------
  // Long station name
  // ----------------------------------------------------------

  else
  {
    scrolling = false;

    scrollWaiting = true;

    scrollPosition = 0;

    scrollTimer = millis();

    lcd.setCursor(0, 0);

    lcd.print("                ");

    lcd.setCursor(0, 0);

    // Initially show first 16 characters
    for (int i = 0; i < 16; i++)
    {
      if (i < (int)scrollText.length())
      {
        lcd.print(scrollText[i]);
      }
      else
      {
        lcd.print(" ");
      }
    }
  }

  // ----------------------------------------------------------
  // Bottom line shows the artist and song title
  // (blank until the station sends them)
  // ----------------------------------------------------------

  restartNowPlayingDisplay();
}


// ============================================================
// DISPLAY STATION PREVIEW
// ============================================================

void displayStationPreview()
{
  // IMPORTANT:
  // The top line remains the CURRENTLY PLAYING station.
  // It must not change while browsing.

  scrolling = false;

  scrollWaiting = false;

  printLCDLine(
    0,
    stations[currentStation].name
  );

  // Only bottom line changes during browsing
  printLCDLine(
    1,
    stations[previewStation].name
  );
}


// ============================================================
// UPDATE TOP LINE SCROLL
// ============================================================

void updateTopLineScroll()
{
  int textLength = scrollText.length();

  // No scrolling required
  if (textLength <= 16)
  {
    return;
  }

  // Initial pause before scrolling starts
  if (scrollWaiting)
  {
    if (millis() - scrollTimer < SCROLL_START_PAUSE)
    {
      return;
    }

    scrollWaiting = false;
    scrolling = true;
    scrollPosition = 0;
  }

  // Scroll timing
  if (millis() - scrollTimer < SCROLL_INTERVAL)
  {
    return;
  }

  scrollTimer = millis();

  // Move one character to the left
  scrollPosition++;

  // Wrap straight back to the start, no blank time
  int cycleLength = textLength + SCROLL_GAP;

  if (scrollPosition >= cycleLength)
  {
    scrollPosition = 0;
  }

  // Draw ONLY line 0
  lcd.setCursor(0, 0);

  for (int lcdPosition = 0; lcdPosition < 16; lcdPosition++)
  {
    int textIndex = (scrollPosition + lcdPosition) % cycleLength;

    if (textIndex < textLength)
    {
      lcd.print(scrollText[textIndex]);
    }
    else
    {
      lcd.print(" ");
    }
  }
}


// ============================================================
// AUDIO TASK
//
// This task owns the Audio library. Only the task calls
// audio.loop() and audio.connecttohost(). The rest of the
// sketch asks for a station with connectToStation(), which
// just stores the station number.
//
// connecttohost() can take several seconds on slow HTTPS
// streams. Because it runs in this task, the LCD and the
// encoder keep working while it connects.
// ============================================================

// Station number the task must start, or -1 for nothing.
// std::atomic makes the hand-over between tasks safe.
std::atomic<int> requestedStation(-1);

TaskHandle_t audioTaskHandle = nullptr;


void audioTask(void *parameter)
{
  int activeStation = -1;

  unsigned long notRunningSince = 0;

  for (;;)
  {
    // ------------------------------------------------------
    // New station requested?
    // ------------------------------------------------------

    int request = requestedStation.exchange(-1);

    if (request >= 0 && request < NUMBER_OF_STATIONS)
    {
      activeStation = request;

      notRunningSince = 0;

      // A title from the previous station must not show up
      dropPendingTitle();

      Serial.println();
      Serial.print("Connecting to: ");
      Serial.println(stations[request].name);
      Serial.print("URL: ");
      Serial.println(stations[request].url);

      audio.connecttohost(stations[request].url);
    }

    // ------------------------------------------------------
    // Run the audio library
    // ------------------------------------------------------

    audio.loop();

    // ------------------------------------------------------
    // Watchdog: a stream that is not running for a long
    // time (dead connection, failed connect) is restarted.
    // ------------------------------------------------------

#if STREAM_WATCHDOG
    if (activeStation >= 0 && WiFi.status() == WL_CONNECTED)
    {
      if (audio.isRunning())
      {
        notRunningSince = 0;
      }
      else if (notRunningSince == 0)
      {
        notRunningSince = millis();
      }
      else if (millis() - notRunningSince > STREAM_RETRY_MS)
      {
        Serial.println("Stream not running: reconnecting");

        notRunningSince = 0;

        // Only if nothing newer was requested meanwhile
        int none = -1;
        requestedStation.compare_exchange_strong(none, activeStation);
      }
    }
#endif

    // Give other tasks a turn
    vTaskDelay(1);
  }
}


void startAudioTask()
{
  xTaskCreatePinnedToCore(
    audioTask,
    "audioTask",
    AUDIO_TASK_STACK,
    nullptr,
    AUDIO_TASK_PRIORITY,
    &audioTaskHandle,
    AUDIO_TASK_CORE
  );
}


// ============================================================
// CONNECT TO STATION
// (hands the request over to the audio task)
// ============================================================

void connectToStation(
  int stationNumber
)
{
  // Forget the previous station's song
  clearNowPlaying();

  Serial.print("Requesting station: ");

  Serial.println(
    stations[stationNumber].name
  );

  requestedStation.store(stationNumber);
}


// ============================================================
// SAVE LAST STATION
// ============================================================

void saveLastStation()
{
  preferences.begin(
    "radio",
    false
  );

  preferences.putInt(
    "station",
    currentStation
  );

  preferences.end();


  Serial.print(
    "Saved station: "
  );

  Serial.print(
    currentStation + 1
  );

  Serial.print(" ");

  Serial.println(
    stations[currentStation].name
  );
}


// ============================================================
// LOAD LAST STATION
// ============================================================

int loadLastStation()
{
  preferences.begin(
    "radio",
    true
  );

  int savedStation =
    preferences.getInt(
      "station",
      0
    );

  preferences.end();


  // Safety check
  if (
    savedStation < 0 ||
    savedStation >= NUMBER_OF_STATIONS
  )
  {
    savedStation = 0;
  }


  Serial.print(
    "Last station: "
  );

  Serial.print(
    savedStation + 1
  );

  Serial.print(" ");

  Serial.println(
    stations[savedStation].name
  );


  return savedStation;
}


// ============================================================
// ============================================================
//
//                  WIFI SETUP FUNCTIONS
//
// ============================================================
// ============================================================


// ============================================================
// ENCODER SETTINGS FOR THE RADIO (STATION BROWSING)
// ============================================================

void configureEncoderForRadio()
{
  // The encoder only reports direction (clockwise or not).
  // The station number is wrapped by the code in loop(),
  // so the encoder itself must NOT wrap: a wrap would make
  // the library report a big jump in the wrong direction.
  rotaryEncoder.setBoundaries(
    0,
    100000,
    false
  );

  rotaryEncoder.setEncoderValue(
    50000
  );

  // Discard any leftover movement
  rotaryEncoder.encoderChanged();
}


// ============================================================
// ENCODER SETTINGS FOR THE WIFI SETUP
// A huge non-wrapping range, so direction is always clear.
// ============================================================

void configureEncoderForSetup()
{
  rotaryEncoder.setBoundaries(
    0,
    100000,
    false
  );

  rotaryEncoder.setEncoderValue(
    50000
  );

  // Discard any leftover movement
  rotaryEncoder.encoderChanged();
}


// ============================================================
// ENCODER STEP: +1 clockwise, -1 counter-clockwise, 0 none
// ============================================================

int encoderStep()
{
  int change =
    rotaryEncoder.encoderChanged();

  if (change > 0)
  {
    return 1;
  }

  if (change < 0)
  {
    return -1;
  }

  return 0;
}


// ============================================================
// BUTTON: SHORT AND LONG PRESS
// A long press is reported while the button is still held.
// ============================================================

#define BTN_NONE   0
#define BTN_SHORT  1
#define BTN_LONG   2


int readButton()
{
  static bool wasDown = false;
  static bool longFired = false;
  static unsigned long lastEdge = 0;
  static unsigned long downSince = 0;

  bool down =
    (digitalRead(ROTARY_ENCODER_BUTTON_PIN) == LOW);

  // Debounced press / release
  if (
    down != wasDown &&
    millis() - lastEdge > 30
  )
  {
    lastEdge = millis();
    wasDown = down;

    if (down)
    {
      downSince = millis();
      longFired = false;
    }
    else if (!longFired)
    {
      return BTN_SHORT;
    }
  }

  // Held long enough
  if (
    wasDown &&
    !longFired &&
    millis() - downSince >= LONG_PRESS_MS
  )
  {
    longFired = true;
    return BTN_LONG;
  }

  return BTN_NONE;
}


void waitForButtonRelease()
{
  while (digitalRead(ROTARY_ENCODER_BUTTON_PIN) == LOW)
  {
    delay(10);
  }

  delay(50);
}


// ============================================================
// SAVED WIFI SLOT STORAGE (FLASH)
// ============================================================

// Flash keys: s1/p1, s2/p2, s3/p3 (name and password per slot)
String slotKey(char prefix, int slot)
{
  String key = String(prefix);

  key += String(slot + 1);

  return key;
}


// Returns true if the slot holds a network
bool loadWiFiSlot(
  int slot,
  String &slotSsid,
  String &slotPassword
)
{
  preferences.begin(
    "wifi",
    true
  );

  slotSsid =
    preferences.getString(slotKey('s', slot).c_str(), "");

  slotPassword =
    preferences.getString(slotKey('p', slot).c_str(), "");

  preferences.end();

  return slotSsid.length() > 0;
}


void saveWiFiSlot(
  int slot,
  const String &slotSsid,
  const String &slotPassword
)
{
  preferences.begin(
    "wifi",
    false
  );

  preferences.putString(slotKey('s', slot).c_str(), slotSsid);
  preferences.putString(slotKey('p', slot).c_str(), slotPassword);

  preferences.end();

  Serial.print("Saved WiFi in slot ");
  Serial.print(slot + 1);
  Serial.print(": ");
  Serial.println(slotSsid);
}


// The older version saved ONE guest WiFi ("ssid" / "pass").
// Move it into the first empty slot, once.
void migrateOldGuestWiFi()
{
  preferences.begin(
    "wifi",
    false
  );

  String oldSsid =
    preferences.getString("ssid", "");

  String oldPassword =
    preferences.getString("pass", "");

  if (oldSsid.length() > 0)
  {
    for (int slot = 0; slot < WIFI_SLOTS; slot++)
    {
      String key = slotKey('s', slot);

      if (preferences.getString(key.c_str(), "").length() == 0)
      {
        preferences.putString(key.c_str(), oldSsid);

        preferences.putString(
          slotKey('p', slot).c_str(),
          oldPassword
        );

        Serial.print("Moved old guest WiFi to slot ");
        Serial.println(slot + 1);

        break;
      }
    }

    preferences.remove("ssid");
    preferences.remove("pass");
  }

  preferences.end();
}


// ============================================================
// CONNECT TO A WIFI NETWORK (WITH TIMEOUT)
// ============================================================

bool connectWiFi(
  const String &networkName,
  const String &networkPassword,
  unsigned long timeoutMs
)
{
  Serial.println();
  Serial.print("Connecting to WiFi: ");
  Serial.println(networkName);

  printLCDLine(0, "Connecting WiFi");
  printLCDLine(1, networkName.c_str());

  WiFi.disconnect();
  WiFi.mode(WIFI_STA);

  if (networkPassword.length() > 0)
  {
    WiFi.begin(
      networkName.c_str(),
      networkPassword.c_str()
    );
  }
  else
  {
    // Open network
    WiFi.begin(
      networkName.c_str()
    );
  }

  unsigned long startTime = millis();

  while (
    WiFi.status() != WL_CONNECTED &&
    millis() - startTime < timeoutMs
  )
  {
    delay(250);

    Serial.print(".");
  }

  Serial.println();

  if (WiFi.status() == WL_CONNECTED)
  {
    return true;
  }

  // Stop further background retries
  WiFi.disconnect();

  return false;
}


// ============================================================
// CONNECT TO THE STRONGEST SAVED NETWORK IN RANGE
// ============================================================

struct SavedCandidate
{
  int slot;
  int rssi;
};


// Returns true once connected to one of the saved networks
bool connectToSavedWiFi()
{
  // Nothing saved yet: go straight to the setup
  bool anySaved = false;

  for (int slot = 0; slot < WIFI_SLOTS; slot++)
  {
    String checkSsid;
    String checkPassword;

    if (loadWiFiSlot(slot, checkSsid, checkPassword))
    {
      anySaved = true;
    }
  }

  if (!anySaved)
  {
    return false;
  }

  printLCDLine(0, "Looking for WiFi");
  printLCDLine(1, "Please wait...");

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);

  int found = WiFi.scanNetworks();

  // Which saved networks are in range, and how strong?
  SavedCandidate candidates[WIFI_SLOTS];

  int count = 0;

  for (int slot = 0; slot < WIFI_SLOTS; slot++)
  {
    String slotSsid;
    String slotPassword;

    if (!loadWiFiSlot(slot, slotSsid, slotPassword))
    {
      continue;
    }

    bool visible = false;
    int strongest = -1000;

    for (int i = 0; i < found; i++)
    {
      if (WiFi.SSID(i) == slotSsid)
      {
        visible = true;

        if (WiFi.RSSI(i) > strongest)
        {
          strongest = WiFi.RSSI(i);
        }
      }
    }

    if (visible)
    {
      candidates[count].slot = slot;
      candidates[count].rssi = strongest;
      count++;
    }
  }

  WiFi.scanDelete();

  // Strongest signal first
  for (int a = 0; a < count - 1; a++)
  {
    for (int b = a + 1; b < count; b++)
    {
      if (candidates[b].rssi > candidates[a].rssi)
      {
        SavedCandidate temp = candidates[a];
        candidates[a] = candidates[b];
        candidates[b] = temp;
      }
    }
  }

  // Try them in that order
  for (int c = 0; c < count; c++)
  {
    String slotSsid;
    String slotPassword;

    loadWiFiSlot(candidates[c].slot, slotSsid, slotPassword);

    Serial.print("Trying slot ");
    Serial.println(candidates[c].slot + 1);

    if (
      connectWiFi(
        slotSsid,
        slotPassword,
        WIFI_CONNECT_TIMEOUT
      )
    )
    {
      return true;
    }
  }

  return false;
}


// ============================================================
// NETWORK LIST (FOR THE SETUP SCREEN)
// ============================================================

struct WifiNetwork
{
  String ssid;
  bool open;
};

std::vector<WifiNetwork> networks;


void scanForNetworks()
{
  printLCDLine(0, "Scanning WiFi...");
  printLCDLine(1, "");

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);

  int found = WiFi.scanNetworks();

  networks.clear();

  for (
    int i = 0;
    i < found && (int)networks.size() < MAX_NETWORKS;
    i++
  )
  {
    String name = WiFi.SSID(i);

    // Skip hidden networks (no name)
    if (name.length() == 0)
    {
      continue;
    }

    // Skip duplicates (several access points, same name)
    bool duplicate = false;

    for (size_t k = 0; k < networks.size(); k++)
    {
      if (networks[k].ssid == name)
      {
        duplicate = true;
        break;
      }
    }

    if (duplicate)
    {
      continue;
    }

    WifiNetwork n;
    n.ssid = name;
    n.open = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN);

    networks.push_back(n);
  }

  WiFi.scanDelete();
}


// Entry text: networks first, then "[Rescan]" at the end
String networkLabel(int index)
{
  if (index < (int)networks.size())
  {
    return networks[index].ssid;
  }

  if (index == (int)networks.size())
  {
    return "[Rescan]";
  }

  return "";
}


void drawNetworkList(int selected)
{
  String line0 = ">" + networkLabel(selected);
  String line1 = " " + networkLabel(selected + 1);

  printLCDLine(0, line0.c_str());
  printLCDLine(1, line1.c_str());
}


// Returns the chosen network index, or -1 for "rescan"
int pickNetwork()
{
  int total = networks.size() + 1;

  int selected = 0;

  drawNetworkList(selected);

  while (true)
  {
    int step = encoderStep();

    if (step != 0)
    {
      selected = (selected + step + total) % total;

      drawNetworkList(selected);
    }

    int button = readButton();

    if (button == BTN_SHORT)
    {
      if (selected < (int)networks.size())
      {
        return selected;
      }

      return -1;
    }

    // Long press = rescan
    if (button == BTN_LONG)
    {
      return -1;
    }

    delay(2);
  }
}


// ============================================================
// PASSWORD ENTRY
// ============================================================

char passwordCharFor(int index)
{
  if (index == 0)
  {
    return BACKSPACE_CHAR;
  }

  return PASSWORD_CHARS[index - 1];
}


void drawPassword(
  const String &typed,
  int charIndex
)
{
  // Typed text + the character currently being chosen
  String shown = typed;

  shown += passwordCharFor(charIndex);

  int length = shown.length();

  // Only the last 16 characters fit on the LCD
  int start = (length > 16) ? length - 16 : 0;

  // The password is typed on LCD line 2
  printLCDLine(
    1,
    shown.substring(start).c_str()
  );

  // Underline cursor under the character being chosen
  lcd.setCursor(length - 1 - start, 1);
}


// Line 1 shows headerText (slot number and network name),
// line 2 is where the password is typed.
// Returns true = password entered, false = go back
bool enterPassword(
  const String &headerText,
  String &result
)
{
  String typed = "";

  // Start on "a" (index 0 is backspace)
  int charIndex = 1;

  printLCDLine(0, headerText.c_str());

  lcd.cursor();

  drawPassword(typed, charIndex);

  while (true)
  {
    int step = encoderStep();

    if (step != 0)
    {
      charIndex =
        (charIndex + step + PASSWORD_ENTRIES) % PASSWORD_ENTRIES;

      drawPassword(typed, charIndex);
    }

    int button = readButton();

    // ------------------------------------------------------
    // SHORT PRESS: accept character and move on
    // ------------------------------------------------------

    if (button == BTN_SHORT)
    {
      if (charIndex == 0)
      {
        // Backspace
        if (typed.length() == 0)
        {
          // Nothing left to delete = go back to network list
          lcd.noCursor();

          return false;
        }

        typed.remove(typed.length() - 1);
      }
      else if (typed.length() < MAX_PASSWORD_LENGTH)
      {
        typed += passwordCharFor(charIndex);

        // Next position starts on "a" again
        charIndex = 1;
      }

      drawPassword(typed, charIndex);
    }

    // ------------------------------------------------------
    // LONG PRESS: finished, save and connect
    // ------------------------------------------------------

    if (button == BTN_LONG)
    {
      if (typed.length() < MIN_PASSWORD_LENGTH)
      {
        printLCDLine(1, "Min 8 characters");

        delay(1500);

        drawPassword(typed, charIndex);
      }
      else
      {
        result = typed;

        lcd.noCursor();

        return true;
      }
    }

    delay(2);
  }
}


// ============================================================
// CHOOSE THE SLOT TO SAVE A NEW NETWORK IN
// ============================================================

void drawSlotPicker(int slot)
{
  String slotSsid;
  String slotPassword;

  bool used = loadWiFiSlot(slot, slotSsid, slotPassword);

  // Line 1: slot number and saved network name
  String line0 = String(slot + 1);

  line0 += ".";

  line0 += used ? slotSsid : String("(empty)");

  printLCDLine(0, line0.c_str());

  // Line 2: saved password (blank if there is none)
  printLCDLine(1, used ? slotPassword.c_str() : "");
}


// Turn = next slot (both lines change), click = update this slot.
// Returns 0..WIFI_SLOTS-1
int pickSaveSlot()
{
  // Start on the first empty slot (or slot 1 if all are used)
  int selected = 0;

  for (int slot = 0; slot < WIFI_SLOTS; slot++)
  {
    String checkSsid;
    String checkPassword;

    if (!loadWiFiSlot(slot, checkSsid, checkPassword))
    {
      selected = slot;
      break;
    }
  }

  drawSlotPicker(selected);

  while (true)
  {
    int step = encoderStep();

    if (step != 0)
    {
      selected = (selected + step + WIFI_SLOTS) % WIFI_SLOTS;

      drawSlotPicker(selected);
    }

    if (readButton() == BTN_SHORT)
    {
      return selected;
    }

    delay(2);
  }
}


// ============================================================
// WIFI SETUP (RUNS UNTIL A NETWORK IS CONNECTED)
// ============================================================

void runWiFiSetup()
{
  Serial.println("Starting WiFi setup");

  waitForButtonRelease();

  configureEncoderForSetup();

  while (true)
  {
    scanForNetworks();

    if (networks.empty())
    {
      printLCDLine(0, "No networks");
      printLCDLine(1, "found. Retrying");

      delay(2000);

      continue;
    }

    int choice = pickNetwork();

    // Rescan requested
    if (choice < 0)
    {
      continue;
    }

    String chosenSsid = networks[choice].ssid;

    String chosenPassword = "";

    // Choose which slot this network will be saved in
    int slot = pickSaveSlot();

    // Open networks need no password
    if (!networks[choice].open)
    {
      String header = String(slot + 1);

      header += ".";

      header += chosenSsid;

      if (!enterPassword(header, chosenPassword))
      {
        // Backspace on an empty password = back to the list
        continue;
      }
    }

    if (
      connectWiFi(
        chosenSsid,
        chosenPassword,
        20000
      )
    )
    {
      // Only saved after a successful connection
      saveWiFiSlot(slot, chosenSsid, chosenPassword);

      String saved = "Saved in slot ";

      saved += String(slot + 1);

      printLCDLine(0, "WiFi connected");
      printLCDLine(1, saved.c_str());

      delay(1500);

      break;
    }

    printLCDLine(0, "Connection failed");
    printLCDLine(1, "Try again");

    delay(2000);
  }

  configureEncoderForRadio();
}


// ============================================================
// WIFI WATCHDOG (RUNS FROM loop)
// If the WiFi drops, try to reconnect. When it is back,
// restart the current station.
// ============================================================

void checkWiFi()
{
  static unsigned long lastCheck = 0;
  static bool wasDown = false;

  if (millis() - lastCheck < WIFI_CHECK_MS)
  {
    return;
  }

  lastCheck = millis();

  if (WiFi.status() == WL_CONNECTED)
  {
    if (wasDown)
    {
      wasDown = false;

      Serial.println("WiFi is back: restarting station");

      connectToStation(currentStation);
    }
  }
  else
  {
    if (!wasDown)
    {
      wasDown = true;

      Serial.println("WiFi lost: reconnecting");
    }

    WiFi.reconnect();
  }
}


// ============================================================
// SETUP
// ============================================================

void setup()
{
  Serial.begin(115200);

  delay(500);


  Serial.println();

  Serial.println(
    "=============================="
  );

  Serial.println(
    "ESP32 INTERNET RADIO"
  );

  Serial.println(
    "=============================="
  );

  // PSRAM must be more than 700000 bytes or the audio buffer fails
  Serial.print("PSRAM size: ");
  Serial.println(ESP.getPsramSize());

  Serial.print("Free heap: ");
  Serial.println(ESP.getFreeHeap());


  // ----------------------------------------------------------
  // LCD
  // ----------------------------------------------------------

  Wire.begin(
    LCD_SDA,
    LCD_SCL
  );

  Wire.setClock(LCD_I2C_CLOCK);

  lcd.init();

  lcd.backlight();

  lcd.clear();


  printLCDLine(
    0,
    "    Waterval    "
  );

  printLCDLine(
    1,
    "   WiFi Radio"
  );


  // ----------------------------------------------------------
  // SPLASH SCREEN
  // Holding the encoder button during the splash screen
  // forces the WiFi setup (for visiting a new place).
  // ----------------------------------------------------------

  pinMode(
    ROTARY_ENCODER_BUTTON_PIN,
    INPUT_PULLUP
  );

  bool forceSetup = false;

  unsigned long splashStart = millis();

  while (millis() - splashStart < 1500)
  {
    if (digitalRead(ROTARY_ENCODER_BUTTON_PIN) == LOW)
    {
      forceSetup = true;
    }

    delay(10);
  }


  // ----------------------------------------------------------
  // LOAD LAST STATION
  // ----------------------------------------------------------

  currentStation =
    loadLastStation();

  previewStation =
    currentStation;


  // ----------------------------------------------------------
  // ROTARY ENCODER
  // ----------------------------------------------------------

  rotaryEncoder.begin();

  rotaryEncoder.setup(
    readEncoderISR
  );

  configureEncoderForRadio();


  // ----------------------------------------------------------
  // WIFI
  // 1. Strongest saved network (slots 1-3) that is in range
  // 2. On-device setup
  // ----------------------------------------------------------

  lcd.clear();

  // Move a guest WiFi saved by the older version into a slot
  migrateOldGuestWiFi();

  bool connected = false;

  if (forceSetup)
  {
    printLCDLine(0, "WiFi setup mode");
    printLCDLine(1, "Release button");

    waitForButtonRelease();
  }
  else
  {
    connected = connectToSavedWiFi();
  }

  if (!connected)
  {
    runWiFiSetup();
  }


  // WiFi power saving makes streams stutter: switch it off,
  // and let the ESP32 reconnect by itself if the WiFi drops.
  WiFi.setSleep(false);

  WiFi.setAutoReconnect(true);


  Serial.println();

  Serial.println(
    "WiFi connected"
  );

  Serial.print(
    "IP address: "
  );

  Serial.println(
    WiFi.localIP()
  );


  // ----------------------------------------------------------
  // AUDIO
  // ----------------------------------------------------------

  audio.setPinout(
    I2S_BCLK,
    I2S_LRC,
    I2S_DOUT
  );


  // Fixed internal volume
  audio.setVolume(
    RADIO_VOLUME
  );


  // ----------------------------------------------------------
  // SONG TITLE CALLBACK (newer Audio library only)
  // ----------------------------------------------------------

#if AUDIO_LIBRARY_NEW_STYLE
  Audio::audio_info_callback = onAudioEvent;
#endif


  // ----------------------------------------------------------
  // START THE AUDIO TASK, THEN ASK IT FOR THE LAST STATION
  // (all setup calls on the audio object are done above)
  // ----------------------------------------------------------

  startAudioTask();

  connectToStation(
    currentStation
  );


  // ----------------------------------------------------------
  // DISPLAY CURRENT STATION
  // ----------------------------------------------------------

  displayCurrentStation();
}


// ============================================================
// MAIN LOOP
// (no audio calls here: the audio task does that)
// ============================================================

void loop()
{
  // ----------------------------------------------------------
  // NOW PLAYING
  // ----------------------------------------------------------

  // Show a new artist / song title if one has arrived
  processNowPlayingQueue();


  // ----------------------------------------------------------
  // WIFI WATCHDOG
  // ----------------------------------------------------------

  checkWiFi();


  // ----------------------------------------------------------
  // ROTARY ENCODER
  // ----------------------------------------------------------

  int encoderChange =
    rotaryEncoder.encoderChanged();


  if (encoderChange != 0)
  {
    /*
       YOUR WORKING ENCODER DIRECTION:

       Clockwise:
           station + 1

       Counter-clockwise:
           station - 1

       We are leaving this exactly as
       you tested successfully.
    */


    if (encoderChange > 0)
    {
      // Clockwise
      previewStation++;
    }
    else
    {
      // Counter-clockwise
      previewStation--;
    }


    // --------------------------------------------------------
    // Wrap around
    // --------------------------------------------------------

    if (previewStation >= NUMBER_OF_STATIONS)
    {
      previewStation = 0;
    }


    if (previewStation < 0)
    {
      previewStation = NUMBER_OF_STATIONS - 1;
    }


    Serial.print(
      "Preview station: "
    );

    Serial.print(
      previewStation + 1
    );

    Serial.print(" ");

    Serial.println(
      stations[previewStation].name
    );


    // --------------------------------------------------------
    // SHOW PREVIEW
    // --------------------------------------------------------

    displayStationPreview();


    // Restart five-second timeout
    lastEncoderActivity =
      millis();

    previewActive = true;
  }


  // ----------------------------------------------------------
  // ROTARY BUTTON
  // ----------------------------------------------------------

  if (
    rotaryEncoder.isEncoderButtonClicked()
  )
  {
    if (previewActive)
    {
      // Select preview station
      currentStation =
        previewStation;


      Serial.print(
        "Selected station: "
      );

      Serial.print(
        currentStation + 1
      );

      Serial.print(" ");

      Serial.println(
        stations[currentStation].name
      );


      // ------------------------------------------------------
      // SAVE STATION
      // ------------------------------------------------------

      saveLastStation();


      // ------------------------------------------------------
      // START STATION (the audio task connects to it)
      // ------------------------------------------------------

      connectToStation(
        currentStation
      );


      // ------------------------------------------------------
      // DISPLAY NEW CURRENT STATION
      // ------------------------------------------------------

      displayCurrentStation();


      previewActive = false;
    }
  }


  // ----------------------------------------------------------
  // PREVIEW TIMEOUT
  // ----------------------------------------------------------

  if (
    previewActive &&
    millis() - lastEncoderActivity >=
    STATION_TIMEOUT
  )
  {
    Serial.println(
      "Preview cancelled"
    );


    previewStation =
      currentStation;


    // Restore current station display
    displayCurrentStation();


    previewActive = false;
  }


  // ----------------------------------------------------------
  // UPDATE LCD SCROLLING
  // ----------------------------------------------------------

  // Line 0 = station name, line 1 = artist and song title.
  //
  // During station preview, scrolling is stopped so
  // the current station remains clearly visible and
  // line 1 shows the previewed station.
  //
  if (!previewActive)
  {
    updateTopLineScroll();

    updateNowPlayingScroll();
  }


  // ----------------------------------------------------------
  // MEMORY MONITOR (optional)
  // ----------------------------------------------------------

#if MEMORY_DEBUG
  static unsigned long memTimer = 0;

  if (millis() - memTimer > 10000)
  {
    memTimer = millis();

    Serial.printf(
      "Heap free: %u  min: %u  PSRAM free: %u\n",
      ESP.getFreeHeap(),
      ESP.getMinFreeHeap(),
      ESP.getFreePsram()
    );
  }
#endif


  // ----------------------------------------------------------
  // BACKGROUND TASKS
  // A short pause: the encoder works by interrupt, so
  // nothing is missed, and it lets the idle task run.
  // ----------------------------------------------------------

  vTaskDelay(pdMS_TO_TICKS(2));
}

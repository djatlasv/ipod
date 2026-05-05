/*
 * bootleg spotify for ESP32
 *
 * it works. mostly. don't ask about the audio stuttering
 * unless you want a 30 minute lecture about PSRAM.
 *
 * if you're reading this, i'm sorry
 */

#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ILI9341.h>
#include <AudioFileSourceSD.h>
#include <AudioGeneratorMP3.h>
#include <AudioGeneratorWAV.h>
#include <AudioOutputI2S.h>
#include <JPEGDEC.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include "types.h"

// ============================== PINS (do NOT touch these again) ==============================
#define SD_CS 21
#define TFT_CS 5
#define TFT_DC 2
#define TFT_RST 4
#define TFT_BL 15
#define I2S_BCK 17
#define I2S_LRC 22
#define I2S_DIN 16

const int ROW_PINS[4] = {32, 33, 25, 26};
const int COL_PINS[4] = {27, 14, 12, 13};
const char KEYS[4][4] = {
  {'D','C','B','A'}, {'#','7','6','1'},
  {'0','2','5','8'}, {'*','9','4','3'}
};

// ============================== COLORS (now with themes, we're evolving) ==============================
#define C_BG     0x0000
#define C_WHITE  0xFFFF
#define C_GRAY   0x8410
#define C_DKGRAY 0x2104
#define C_LTGRAY 0x3186
#define C_RED    0xF800

// themes: because one color gets boring after a while
// the accent color is the personality of the whole UI
struct Theme { const char* name; uint16_t accent; };
const Theme themes[] = {
  {"Spotify",   0x1BE5},  // the classic green. OG.
  {"Ocean",     0x055F},  // deep blue, for when you're feeling moody
  {"Sunset",    0xFB40},  // orange, like a california sunset (or a warning sign)
  {"Rose",      0xF8B2},  // pink, because real men use pink themes
  {"Grape",     0x981F},  // purple, the color of royalty and bad decisions
  {"Lemon",     0xFFE0},  // yellow, very visible, very aggressive
  {"Ice",       0x07FF},  // cyan, cold and refreshing like your ex's heart
  {"Mono",      0xFFFF},  // white, for minimalists and people who hate fun
};
#define THEME_COUNT (sizeof(themes)/sizeof(themes[0]))
int curTheme = 0;
uint16_t accent = 0x1BE5;  // current accent color, starts as spotify green

// load theme from SD so your aesthetic choice survives a reboot
void loadTheme() {
  File f = SD.open("/theme.txt");
  if (f) {
    int t = f.parseInt();
    f.close();
    if (t >= 0 && t < (int)THEME_COUNT) {
      curTheme = t;
      accent = themes[t].accent;
      Serial.printf("Theme loaded: %s (you have taste)\n", themes[t].name);
    }
  }
}

void saveTheme() {
  File f = SD.open("/theme.txt", FILE_WRITE);
  if (f) { f.println(curTheme); f.close(); }
}

extern bool needRedraw;
void cycleTheme() {
  curTheme = (curTheme + 1) % THEME_COUNT;
  accent = themes[curTheme].accent;
  saveTheme();
  needRedraw = true;
  Serial.printf("Theme: %s\n", themes[curTheme].name);
}

// ============================== the important stuff ==============================
Adafruit_ILI9341 tft = Adafruit_ILI9341(TFT_CS, TFT_DC, TFT_RST);
AudioOutputI2S    *audioOut = nullptr;
AudioFileSourceSD *fileSrc  = nullptr;
AudioGenerator    *gen      = nullptr;
JPEGDEC            jpeg;

// ============================== ALBUM ART (we're basically an art gallery now) ==============================
// 150KB should hold most album art. if your MP3 has a 4K wallpaper embedded in it
// that's between you and God
#define ART_MAX_SIZE 150000
uint8_t *artBuf = nullptr;
uint32_t artBufLen = 0;
bool     hasArt = false;

// JPEGDEC callback: decoded pixel blocks go straight to the display
// it's like a bucket brigade but for pixels
int jpegDrawCB(JPEGDRAW *pDraw) {
  tft.startWrite();
  tft.setAddrWindow(pDraw->x, pDraw->y, pDraw->iWidth, pDraw->iHeight);
  tft.writePixels(pDraw->pPixels, pDraw->iWidth * pDraw->iHeight);
  tft.endWrite();
  return 1;
}

// ============================== songs go here (200 should be enough for anyone) ==============================
#define MAX_SONGS  200
#define MAX_PATH   80
#define MAX_TITLE  30
#define MAX_ARTIST 24

struct Song {
  char path[MAX_PATH];
  char title[MAX_TITLE];
  char artist[MAX_ARTIST];
  uint32_t size;
  uint16_t duration;
};

Song songs[MAX_SONGS];
int songCount = 0;

#define MAX_PLAYLISTS 20
struct Playlist {
  char name[24];
  int startIdx;
  int count;
};
Playlist playlists[MAX_PLAYLISTS];
int playlistCount = 0;

// ============================== state (this grew out of control lol) ==============================
Screen screen = SCR_MENU, prevScreen = SCR_MENU;

bool playing=false, paused=false, shuffleOn=false, repeatOn=false;
int volumeStep = 10;
// 0.75 max gain so bass doesn't clip and sound like a dying robot
#define VOL_MAX   0.75f
#define VOL_FLOAT (volumeStep * VOL_MAX / 20.0f)
#define VOL_PCT   (volumeStep * 5)
int curSong=0, libSel=0, libScroll=0, menuSel=0, menuScroll=0, settSel=0, plSel=0, plScroll=0;

// what slice of the song list we're looking at vs playing from
int viewStart=0, viewEnd=0;
int playScopeStart=0, playScopeEnd=0;
bool needRedraw = true;
unsigned long playStartMs=0, totalPauseMs=0, pauseStartMs=0;

// ============================== keypad (the physical one, not a touchscreen, we're classy) ==============================
char lastKey=0; unsigned long keyTime=0;

char scanKeypad() {
  for (int r=0;r<4;r++) {
    pinMode(ROW_PINS[r],OUTPUT); digitalWrite(ROW_PINS[r],LOW);
    for (int c=0;c<4;c++) {
      pinMode(COL_PINS[c],INPUT_PULLUP); delayMicroseconds(10);
      if (!digitalRead(COL_PINS[c])) { pinMode(ROW_PINS[r],INPUT); return KEYS[r][c]; }
    }
    pinMode(ROW_PINS[r],INPUT);
  }
  return 0;
}

char getKey() {
  char k=scanKeypad(); unsigned long now=millis();
  if (!k) { lastKey=0; return 0; }
  if (k!=lastKey) { lastKey=k; keyTime=now; return k; }
  if (now-keyTime>400) { keyTime=now-250; return k; }
  return 0;
}

// ============================== helpers (the glue holding this together) ==============================
void drawCenter(const char* s,int y,int sz,uint16_t fg,uint16_t bg) {
  tft.setTextSize(sz);tft.setTextColor(fg,bg);
  tft.setCursor(max(0,(320-(int)strlen(s)*6*sz)/2),y);tft.print(s);
}
void drawRight(const char* s,int rx,int y,int sz,uint16_t fg,uint16_t bg) {
  tft.setTextSize(sz);tft.setTextColor(fg,bg);
  tft.setCursor(rx-(int)strlen(s)*6*sz,y);tft.print(s);
}

bool isMp3(const char* n){int l=strlen(n);return l>=5&&strcasecmp(n+l-4,".mp3")==0;}
bool isWav(const char* n){int l=strlen(n);return l>=5&&strcasecmp(n+l-4,".wav")==0;}
bool isAudio(const char* n){return isMp3(n)||isWav(n);}

// "Artist - Title.mp3" parsing, or "Unknown" if you're too lazy to name your files
void parseSongName(int idx) {
  const char* sl=strrchr(songs[idx].path,'/');
  const char* base=sl?sl+1:songs[idx].path;
  char name[MAX_TITLE+MAX_ARTIST];
  strncpy(name,base,sizeof(name)-1);name[sizeof(name)-1]='\0';
  char* dot=strrchr(name,'.'); if(dot)*dot='\0';
  char* dash=strstr(name," - ");
  if(dash){*dash='\0';strncpy(songs[idx].artist,name,MAX_ARTIST-1);strncpy(songs[idx].title,dash+3,MAX_TITLE-1);}
  else{strncpy(songs[idx].title,name,MAX_TITLE-1);strcpy(songs[idx].artist,"Unknown");}
  songs[idx].title[MAX_TITLE-1]='\0';songs[idx].artist[MAX_ARTIST-1]='\0';
}

void addFilesFromDir(const char* dirPath) {
  File dir=SD.open(dirPath); if(!dir||!dir.isDirectory()) return;
  File f=dir.openNextFile();
  while(f&&songCount<MAX_SONGS) {
    const char* nm=f.name(); const char* base=strrchr(nm,'/'); base=base?base+1:nm;
    if(base[0]=='.'||f.isDirectory()){f.close();f=dir.openNextFile();continue;}
    if(isAudio(base)){
      if(nm[0]=='/')strncpy(songs[songCount].path,nm,MAX_PATH-1);
      else snprintf(songs[songCount].path,MAX_PATH,"%s/%s",dirPath,base);
      songs[songCount].path[MAX_PATH-1]='\0';
      songs[songCount].size=f.size();
      parseSongName(songCount);
      calcDuration(songCount);
      songCount++;
    }
    f.close();f=dir.openNextFile();
  }
  dir.close();
}

// bubble sort because we have like 20 songs, not a million
void sortRange(int start, int end) {
  for(int i=start;i<end-1;i++)for(int j=i+1;j<end;j++)
    if(strcasecmp(songs[i].title,songs[j].title)>0){Song t=songs[i];songs[i]=songs[j];songs[j]=t;}
}

// root files become "Music", each folder becomes its own playlist
void scanMusic() {
  int rootStart = songCount;
  addFilesFromDir("/");
  if (songCount > rootStart && playlistCount < MAX_PLAYLISTS) {
    strcpy(playlists[playlistCount].name, "Music");
    playlists[playlistCount].startIdx = rootStart;
    playlists[playlistCount].count = songCount - rootStart;
    sortRange(rootStart, songCount);
    playlistCount++;
  }

  File root=SD.open("/"); if(!root) return;
  File f=root.openNextFile();
  while(f && playlistCount<MAX_PLAYLISTS && songCount<MAX_SONGS) {
    const char* nm=f.name(); const char* base=strrchr(nm,'/'); base=base?base+1:nm;
    if(f.isDirectory() && base[0]!='.') {
      char path[MAX_PATH];
      if(nm[0]=='/')strncpy(path,nm,MAX_PATH-1);
      else snprintf(path,MAX_PATH,"/%s",base);
      path[MAX_PATH-1]='\0';

      int plStart = songCount;
      addFilesFromDir(path);
      if (songCount > plStart) {
        strncpy(playlists[playlistCount].name, base, 23);
        playlists[playlistCount].name[23]='\0';
        playlists[playlistCount].startIdx = plStart;
        playlists[playlistCount].count = songCount - plStart;
        sortRange(plStart, songCount);
        playlistCount++;
      }
    }
    f.close();f=root.openNextFile();
  }
  root.close();
}

// more bubble sort. we're consistent at least
void sortPlaylists() {
  for(int i=0;i<playlistCount-1;i++)for(int j=i+1;j<playlistCount;j++)
    if(strcasecmp(playlists[i].name,playlists[j].name)>0){
      Playlist t=playlists[i];playlists[i]=playlists[j];playlists[j]=t;
    }
}

// ============================== audio (the reason for 90% of the crashes) ==============================
volatile bool songEndedFlag = false;

unsigned long getElapsed(){if(paused)return pauseStartMs-playStartMs-totalPauseMs;if(playing)return millis()-playStartMs-totalPauseMs;return 0;}
int getDuration(int idx){return songs[idx].duration ? songs[idx].duration : 180;}

// actual MP3 header parsing to get duration. surprisingly this works
void calcDuration(int idx) {
  if (isWav(songs[idx].path)) {
    songs[idx].duration = songs[idx].size / 176400;
    return;
  }
  File f = SD.open(songs[idx].path);
  if (!f) { songs[idx].duration = songs[idx].size/20000; return; }

  // skip past the ID3 tag nobody asked for
  uint32_t offset = 0;
  uint8_t hdr[10];
  if (f.read(hdr,10)==10 && hdr[0]=='I' && hdr[1]=='D' && hdr[2]=='3') {
    offset = 10 + (((uint32_t)hdr[6]<<21)|((uint32_t)hdr[7]<<14)|((uint32_t)hdr[8]<<7)|hdr[9]);
  }
  f.seek(offset);

  // hunt for the sync word like it owes us money
  static const int br_v1l3[] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0};
  static const int br_v2l3[] = {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160,0};
  int bitrate = 0;
  for (int tries=0; tries<4096 && f.available(); tries++) {
    uint8_t b1 = f.read();
    if (b1 != 0xFF) continue;
    uint8_t b2 = f.read(); tries++;
    if ((b2 & 0xE0) != 0xE0) continue;
    uint8_t b3 = f.read();
    int ver = (b2>>3)&3;
    int layer = (b2>>1)&3;
    int brIdx = (b3>>4)&0xF;
    if (layer==1 && brIdx>0 && brIdx<15) {
      bitrate = (ver==3) ? br_v1l3[brIdx] : br_v2l3[brIdx];
      break;
    }
  }
  f.close();

  if (bitrate > 0) {
    uint32_t audioBytes = songs[idx].size - offset;
    songs[idx].duration = (uint16_t)(audioBytes * 8UL / ((uint32_t)bitrate * 1000UL));
  } else {
    songs[idx].duration = songs[idx].size / 20000;
  }
}

// shove audio samples out during screen draws so it doesn't skip
void feedAudio() {
  if(!playing || !gen || paused) return;
  unsigned long t = micros();
  while(micros() - t < 8000) {
    if(!gen->isRunning() || !gen->loop()) {
      songEndedFlag=true;
      return;
    }
  }
}

// stop() first, questions later. always call stop even if isRunning is false,
// because the DMA buffers don't care about your booleans
void stopPlay(){
  playing=false;paused=false;
  if(gen){gen->stop();delete gen;gen=nullptr;}
  if(fileSrc){delete fileSrc;fileSrc=nullptr;}
  if(audioOut){audioOut->stop();audioOut->SetGain(VOL_FLOAT);}
  freeAlbumArt();
  delay(20); // let the DMA buffers finish their business
}

void playSong(int idx) {
  if(idx<0||idx>=songCount)return; stopPlay();
  // load album art BEFORE opening the audio file, because both hit the SD card
  // and the SPI bus doesn't like sharing (it's an only child)
  loadAlbumArt(idx);
  fileSrc=new AudioFileSourceSD(songs[idx].path);
  if(isMp3(songs[idx].path))gen=new AudioGeneratorMP3();else gen=new AudioGeneratorWAV();
  if(!gen->begin(fileSrc,audioOut)){Serial.println("begin failed");stopPlay();return;}
  curSong=idx;playing=true;paused=false;playStartMs=millis();totalPauseMs=0;needRedraw=true;
  playScopeStart=viewStart;playScopeEnd=viewEnd;
  if(idx<playScopeStart||idx>=playScopeEnd){playScopeStart=0;playScopeEnd=songCount;}
  Serial.print("Playing: ");Serial.println(songs[idx].title);
}

// mute-based pause. the decoder keeps running, it just screams into the void at volume 0
void togglePause(){
  if(playing&&!paused){
    audioOut->SetGain(0.0);
    pauseStartMs=millis();paused=true;
  }else if(paused){
    audioOut->SetGain(VOL_FLOAT);
    totalPauseMs+=millis()-pauseStartMs;paused=false;
  }else if(songCount>0){playSong(curSong);return;}
  needRedraw=true;
}
void nextSong(){int scopeLen=playScopeEnd-playScopeStart;if(scopeLen<=0)return;int n=shuffleOn?(playScopeStart+random(0,scopeLen)):(curSong+1);if(n>=playScopeEnd)n=repeatOn?playScopeStart:playScopeEnd-1;playSong(n);libSel=curSong;}
void prevSong(){if(getElapsed()>3000){playSong(curSong);return;}int p=curSong-1;if(p<playScopeStart)p=repeatOn?playScopeEnd-1:playScopeStart;playSong(p);libSel=curSong;}
void onSongEnd(){
  Serial.println("Song ended, RIP");
  stopPlay();
  if(repeatOn||curSong<playScopeEnd-1||shuffleOn){
    nextSong();
  } else {
    needRedraw=true;
  }
}

// ============================== ALBUM ART LOADING (archeology but for JPEGs) ==============================

// dig through the ID3v2 tag looking for an APIC frame (embedded JPEG)
// supports ID3v2.3 and v2.4 because the spec authors couldn't agree on anything
bool extractID3Art(const char* path) {
  File f = SD.open(path);
  if (!f) return false;

  uint8_t hdr[10];
  if (f.read(hdr, 10) != 10 || hdr[0]!='I' || hdr[1]!='D' || hdr[2]!='3') {
    f.close(); return false;
  }

  uint8_t majorVer = hdr[3];
  uint32_t tagSize = ((uint32_t)hdr[6]<<21)|((uint32_t)hdr[7]<<14)|((uint32_t)hdr[8]<<7)|hdr[9];
  uint32_t tagEnd = 10 + tagSize;
  uint32_t pos = 10;

  while (pos + 10 < tagEnd) {
    uint8_t fhdr[10];
    f.seek(pos);
    if (f.read(fhdr, 10) != 10) break;

    if (fhdr[0] == 0) break; // hit padding, we're done here

    uint32_t frameSize;
    if (majorVer >= 4) {
      frameSize = ((uint32_t)fhdr[4]<<21)|((uint32_t)fhdr[5]<<14)|((uint32_t)fhdr[6]<<7)|fhdr[7]; // syncsafe, because normal integers were too easy
    } else {
      frameSize = ((uint32_t)fhdr[4]<<24)|((uint32_t)fhdr[5]<<16)|((uint32_t)fhdr[6]<<8)|fhdr[7]; // plain big-endian like a normal person
    }
    if (frameSize == 0 || frameSize > tagSize) break;

    bool isAPIC = (fhdr[0]=='A' && fhdr[1]=='P' && fhdr[2]=='I' && fhdr[3]=='C');
    if (isAPIC) {
      // found it! now wade through the APIC frame structure
      uint32_t dataStart = pos + 10;
      f.seek(dataStart);

      uint8_t encoding = f.read();

      // skip MIME type (null-terminated, usually "image/jpeg" or "image/png")
      while (f.position() < dataStart + frameSize) {
        if (f.read() == 0) break;
      }

      f.read();  // picture type (0x03 = front cover, but we'll take anything at this point)

      // skip description (null-terminated, encoding-dependent, usually empty, always annoying)
      if (encoding == 0 || encoding == 3) {
        while (f.position() < dataStart + frameSize) {
          if (f.read() == 0) break;
        }
      } else {
        // UTF-16: double null terminator because one wasn't enough
        uint8_t prev = 1;
        while (f.position() < dataStart + frameSize) {
          uint8_t b = f.read();
          if (b == 0 && prev == 0) break;
          prev = b;
        }
      }

      uint32_t imgStart = f.position();
      uint32_t imgLen = frameSize - (imgStart - dataStart);

      if (imgLen > 0 && imgLen < ART_MAX_SIZE) {
        // try PSRAM first (the rich people's RAM), fall back to regular heap
        // but only if we actually have enough RAM (OOM = instant reboot = bad vibes)
        if (psramFound()) artBuf = (uint8_t*)ps_malloc(imgLen);
        else if (imgLen < 40000 && ESP.getFreeHeap() > imgLen + 20000) artBuf = (uint8_t*)malloc(imgLen);
        if (artBuf) {
          f.seek(imgStart);
          f.read(artBuf, imgLen);
          artBufLen = imgLen;
          f.close();
          Serial.printf("Album art: %d bytes from ID3 (nice)\n", imgLen);
          return true;
        }
      }
    }
    pos += 10 + frameSize;
  }
  f.close();
  return false;
}

// plan B: look for cover.jpg in the same folder
// if you're the kind of person who organizes their music with cover art files, respect
bool loadCoverJpg(const char* songPath) {
  char dir[MAX_PATH];
  strncpy(dir, songPath, MAX_PATH-1); dir[MAX_PATH-1]='\0';
  char* lastSlash = strrchr(dir, '/');
  if (lastSlash) *(lastSlash+1) = '\0';
  else strcpy(dir, "/");

  // try every possible name because everyone names these differently
  const char* coverNames[] = {"cover.jpg","Cover.jpg","folder.jpg","Folder.jpg","album.jpg","Album.jpg"};
  for (int i = 0; i < 6; i++) {
    char coverPath[MAX_PATH];
    snprintf(coverPath, MAX_PATH, "%s%s", dir, coverNames[i]);
    File f = SD.open(coverPath);
    if (f) {
      uint32_t sz = f.size();
      if (sz > 0 && sz < ART_MAX_SIZE) {
        if (psramFound()) artBuf = (uint8_t*)ps_malloc(sz);
        else if (sz < 40000 && ESP.getFreeHeap() > sz + 20000) artBuf = (uint8_t*)malloc(sz);
        if (artBuf) {
          f.read(artBuf, sz);
          artBufLen = sz;
          f.close();
          Serial.printf("Album art: %s (%d bytes)\n", coverPath, sz);
          return true;
        }
      }
      f.close();
    }
  }
  return false;
}

void freeAlbumArt() {
  if (artBuf) { free(artBuf); artBuf = nullptr; }
  artBufLen = 0;
  hasArt = false;
}

// try embedded art first, then cover.jpg, then give up and show the sad vinyl circle
void loadAlbumArt(int idx) {
  freeAlbumArt();
  if (isMp3(songs[idx].path)) {
    hasArt = extractID3Art(songs[idx].path);
  }
  if (!hasArt) {
    hasArt = loadCoverJpg(songs[idx].path);
  }
}

// render album art JPEG into a bounding box, auto-scaling because
// nobody embeds 100x100 album art (it's always 600x600 for some reason)
void drawAlbumArt(int bx, int by, int bw, int bh) {
  if (!hasArt || !artBuf || artBufLen == 0) return;

  if (jpeg.openRAM(artBuf, artBufLen, jpegDrawCB)) {
    int imgW = jpeg.getWidth();
    int imgH = jpeg.getHeight();

    // pick scale factor to fit in bounding box
    int scale = 0;
    int sw = imgW, sh = imgH;
    if (sw > bw || sh > bh) { scale = JPEG_SCALE_HALF;    sw = imgW/2; sh = imgH/2; }
    if (sw > bw || sh > bh) { scale = JPEG_SCALE_QUARTER; sw = imgW/4; sh = imgH/4; }
    if (sw > bw || sh > bh) { scale = JPEG_SCALE_EIGHTH;  sw = imgW/8; sh = imgH/8; }

    int ox = bx + (bw - sw) / 2;
    int oy = by + (bh - sh) / 2;

    jpeg.setPixelType(RGB565_LITTLE_ENDIAN);
    jpeg.decode(ox, oy, scale);
    jpeg.close();
  } else {
    Serial.println("JPEG decode failed, back to the vinyl circle of shame");
  }
}

// ============================== screens (where all the pixels go) ==============================
void drawSplash(){tft.fillScreen(C_BG);tft.fillRoundRect(60,50,200,70,8,accent);tft.setTextSize(4);tft.setTextColor(C_BG);tft.setCursor((320-4*24)/2,62);tft.print("iPod");drawCenter("Music Player",140,2,C_GRAY,C_BG);char buf[24];sprintf(buf,"%d songs found",songCount);drawCenter(buf,170,1,C_LTGRAY,C_BG);}

const char* menuItems[]={"Now Playing","Library","Playlists","Settings","Games"};const int menuCount=5;
void drawMenu(){
  const int VIS=4,ITEM_H=38,LIST_Y=44,BAR_TOP=42,BAR_BOT=192;
  tft.fillScreen(C_BG);feedAudio();
  tft.setTextSize(3);tft.setTextColor(accent,C_BG);tft.setCursor(10,10);tft.print("Menu");feedAudio();
  tft.drawFastHLine(0,40,312,C_DKGRAY);
  int y=LIST_Y;
  for(int i=menuScroll;i<min(menuCount,menuScroll+VIS);i++){
    feedAudio();
    if(i==menuSel){tft.fillRoundRect(8,y,300,ITEM_H-4,5,accent);tft.setTextColor(C_BG,accent);}
    else tft.setTextColor(C_WHITE,C_BG);
    tft.setTextSize(2);tft.setCursor(20,y+10);tft.print(menuItems[i]);y+=ITEM_H;
  }
  feedAudio();
  // scroll indicator
  if(menuCount>VIS){
    int bh=(BAR_BOT-BAR_TOP)/menuCount;
    tft.fillRect(314,BAR_TOP,4,BAR_BOT-BAR_TOP,C_DKGRAY);
    tft.fillRect(314,BAR_TOP+menuScroll*bh,4,bh*VIS,accent);
  }
  feedAudio();
  if(playing||paused){
    tft.drawFastHLine(0,196,320,C_DKGRAY);feedAudio();
    tft.setTextSize(1);tft.setTextColor(accent,C_BG);tft.setCursor(8,204);tft.print(paused?">   ":"||  ");
    tft.setTextColor(C_WHITE,C_BG);tft.print(songs[curSong].title);feedAudio();
    tft.setTextColor(C_GRAY,C_BG);tft.setCursor(8,216);tft.print(songs[curSong].artist);feedAudio();
  }
  tft.setTextSize(1);tft.setTextColor(C_LTGRAY,C_BG);tft.setCursor(8,230);tft.print("2/8:Nav 5:Sel #:NowPlaying");feedAudio();
}

#define LIB_VIS 7
#define LIB_ROWH 26
#define LIB_Y 36
void drawLibRow(int idx){
  int row=idx-libScroll;if(row<0||row>=LIB_VIS)return;
  int y=LIB_Y+row*LIB_ROWH;bool isSel=(idx==libSel);
  uint16_t bg=isSel?accent:C_BG,tfg=isSel?C_BG:C_WHITE,afg=isSel?C_BG:C_GRAY;
  tft.fillRect(0,y,312,LIB_ROWH,bg);feedAudio();
  if(idx==curSong&&(playing||paused)){tft.setTextSize(1);tft.setTextColor(isSel?C_BG:accent,bg);tft.setCursor(4,y+4);tft.print(paused?">":"||");}
  tft.setTextSize(1);tft.setTextColor(tfg,bg);tft.setCursor(18,y+2);tft.print(songs[idx].title);feedAudio();
  tft.setTextColor(afg,bg);tft.setCursor(18,y+14);tft.print(songs[idx].artist);feedAudio();
  int dur=getDuration(idx);char tb[8];sprintf(tb,"%d:%02d",dur/60,dur%60);drawRight(tb,308,y+14,1,afg,bg);
}
void drawLibrary(){
  tft.fillScreen(C_BG);feedAudio();
  const char* title = "Library";
  if(viewStart>0 || viewEnd<songCount) {
    for(int i=0;i<playlistCount;i++)
      if(playlists[i].startIdx==viewStart && playlists[i].count==viewEnd-viewStart){title=playlists[i].name;break;}
  }
  tft.setTextSize(2);tft.setTextColor(accent,C_BG);tft.setCursor(10,8);tft.print(title);feedAudio();
  char buf[16];sprintf(buf,"%d songs",viewEnd-viewStart);drawRight(buf,310,12,1,C_GRAY,C_BG);feedAudio();
  tft.drawFastHLine(0,30,320,C_DKGRAY);
  if(viewEnd<=viewStart){drawCenter("No songs found",100,2,C_GRAY,C_BG);return;}
  for(int i=0;i<LIB_VIS;i++){
    feedAudio();
    int idx=libScroll+i;
    if(idx<viewEnd)drawLibRow(idx);
    else tft.fillRect(0,LIB_Y+i*LIB_ROWH,320,LIB_ROWH,C_BG);
  }
  feedAudio();
  int n=viewEnd-viewStart;
  int ba=LIB_VIS*LIB_ROWH;tft.fillRect(314,LIB_Y,5,ba,C_DKGRAY);feedAudio();
  if(n>LIB_VIS){int bH=max(8,ba*LIB_VIS/n);int bY=LIB_Y+(int)((long)(libScroll-viewStart)*(ba-bH)/max(1,n-LIB_VIS));tft.fillRect(314,bY,5,bH,accent);}
  tft.setTextSize(1);tft.setTextColor(C_LTGRAY,C_BG);tft.setCursor(8,232);tft.print("2/8:Scroll 5:Play *:Back #:NowPl");feedAudio();
}
void drawNowPlaying(){
  tft.fillScreen(C_BG);feedAudio();
  if(songCount==0){drawCenter("No songs",110,2,C_GRAY,C_BG);return;}
  // album art area (the main event)
  int ax=100,ay=8,as=100;
  tft.fillRoundRect(ax,ay,as,as,8,C_DKGRAY);feedAudio();

  if (hasArt && artBuf) {
    // we have actual album art! look at us, all fancy
    drawAlbumArt(ax, ay, as, as);
    feedAudio();
  } else {
    // no art found, back to the trusty vinyl circle placeholder
    tft.fillCircle(ax+as/2,ay+as/2,22,accent);feedAudio();
    tft.fillCircle(ax+as/2,ay+as/2,8,C_DKGRAY);feedAudio();
  }
  drawCenter(songs[curSong].title,ay+as+10,2,C_WHITE,C_BG);feedAudio();
  drawCenter(songs[curSong].artist,ay+as+30,1,C_GRAY,C_BG);feedAudio();
  int cy=158;
  tft.setTextSize(1);tft.setTextColor(shuffleOn?accent:C_GRAY,C_BG);tft.setCursor(20,cy+4);tft.print("SHF");feedAudio();
  tft.setTextColor(C_WHITE,C_BG);tft.setTextSize(2);tft.setCursor(70,cy);tft.print("|<<");feedAudio();
  tft.setTextColor(accent,C_BG);tft.setTextSize(3);bool isActive=playing&&!paused;int pw=(isActive?2:1)*18;tft.setCursor((320-pw)/2,cy-4);tft.print(isActive?"||":">");feedAudio();
  tft.setTextColor(C_WHITE,C_BG);tft.setTextSize(2);tft.setCursor(220,cy);tft.print(">>|");feedAudio();
  tft.setTextSize(1);tft.setTextColor(repeatOn?accent:C_GRAY,C_BG);tft.setCursor(286,cy+4);tft.print("RPT");feedAudio();
  int bx=30,by=198,bw=260;unsigned long elMs=getElapsed();int elSec=elMs/1000;int totSec=getDuration(curSong);if(totSec<1)totSec=1;int pct=min(100,(int)(elSec*100/totSec));
  tft.fillRect(bx,by,bw,4,C_DKGRAY);feedAudio();
  int fillW=bw*pct/100;if(fillW>0)tft.fillRect(bx,by,fillW,4,accent);feedAudio();
  tft.fillCircle(bx+fillW,by+2,4,accent);feedAudio();
  char tbuf[8];tft.setTextSize(1);tft.setTextColor(C_GRAY,C_BG);
  sprintf(tbuf,"%d:%02d",elSec/60,elSec%60);tft.setCursor(bx,by+8);tft.print(tbuf);feedAudio();
  sprintf(tbuf,"%d:%02d",totSec/60,totSec%60);drawRight(tbuf,bx+bw,by+8,1,C_GRAY,C_BG);feedAudio();
  int vx=30,vy=218,vw=260;
  tft.fillRect(vx,vy,vw,3,C_DKGRAY);feedAudio();
  tft.fillRect(vx,vy,vw*volumeStep/20,3,accent);feedAudio();
  tft.setTextSize(1);tft.setTextColor(C_GRAY,C_BG);tft.setCursor(vx,vy+6);tft.print("Vol");feedAudio();
  char vb[8];sprintf(vb,"%d%%",VOL_PCT);drawRight(vb,vx+vw,vy+6,1,C_GRAY,C_BG);feedAudio();
  tft.setTextColor(C_LTGRAY,C_BG);tft.setCursor(8,232);tft.print("4/6:Trk 5:Pause 1/3:Vol 7:Shf 9:Rpt");feedAudio();
}

const char* settItems[]={"Shuffle","Repeat","Theme"};const int settCount=3;

// ---- playlists screen (folders = playlists, it's not rocket science) ----
#define PL_VIS 7
#define PL_ROWH 26
#define PL_Y 36
void drawPlaylists(){
  tft.fillScreen(C_BG);feedAudio();
  tft.setTextSize(2);tft.setTextColor(accent,C_BG);tft.setCursor(10,8);tft.print("Playlists");feedAudio();
  char buf[16];sprintf(buf,"%d lists",playlistCount);drawRight(buf,310,12,1,C_GRAY,C_BG);feedAudio();
  tft.drawFastHLine(0,30,320,C_DKGRAY);
  if(playlistCount==0){drawCenter("No playlists",100,2,C_GRAY,C_BG);return;}
  for(int i=0;i<PL_VIS;i++){
    feedAudio();
    int idx=plScroll+i;
    int y=PL_Y+i*PL_ROWH;
    if(idx>=playlistCount){tft.fillRect(0,y,320,PL_ROWH,C_BG);continue;}
    bool isSel=(idx==plSel);
    uint16_t bg=isSel?accent:C_BG,fg=isSel?C_BG:C_WHITE,sfg=isSel?C_BG:C_GRAY;
    tft.fillRect(0,y,312,PL_ROWH,bg);feedAudio();
    tft.setTextSize(2);tft.setTextColor(fg,bg);tft.setCursor(10,y+4);tft.print(playlists[idx].name);feedAudio();
    char cbuf[16];sprintf(cbuf,"%d",playlists[idx].count);drawRight(cbuf,308,y+8,1,sfg,bg);
  }
  feedAudio();
  int ba=PL_VIS*PL_ROWH;tft.fillRect(314,PL_Y,5,ba,C_DKGRAY);feedAudio();
  if(playlistCount>PL_VIS){int bH=max(8,ba*PL_VIS/playlistCount);int bY=PL_Y+(int)((long)plScroll*(ba-bH)/max(1,playlistCount-PL_VIS));tft.fillRect(314,bY,5,bH,accent);}
  tft.setTextSize(1);tft.setTextColor(C_LTGRAY,C_BG);tft.setCursor(8,232);tft.print("2/8:Nav 5:Open *:Back");feedAudio();
}

void drawSettings(){
  tft.fillScreen(C_BG);feedAudio();
  tft.setTextSize(3);tft.setTextColor(accent,C_BG);tft.setCursor(10,10);tft.print("Settings");feedAudio();
  tft.drawFastHLine(0,40,320,C_DKGRAY);int y=55;
  for(int i=0;i<settCount;i++){
    feedAudio();
    if(i==settSel){tft.fillRoundRect(8,y-4,304,32,5,accent);tft.setTextColor(C_BG);}else tft.setTextColor(C_WHITE,C_BG);
    feedAudio();
    tft.setTextSize(2);tft.setCursor(20,y+2);tft.print(settItems[i]);
    const char*v="";
    if(i==0) v=shuffleOn?"ON":"OFF";
    else if(i==1) v=repeatOn?"ON":"OFF";
    else if(i==2) v=themes[curTheme].name;
    uint16_t bg2=(i==settSel)?accent:C_BG;drawRight(v,300,y+2,2,(i==settSel)?C_BG:C_GRAY,bg2);y+=42;
  }
  feedAudio();
  int vy=160;tft.setTextSize(2);tft.setTextColor(C_WHITE,C_BG);tft.setCursor(20,vy);tft.print("Volume");feedAudio();
  char vb[8];sprintf(vb,"%d%%",VOL_PCT);drawRight(vb,300,vy,2,C_GRAY,C_BG);feedAudio();
  int vbx=20,vby=vy+24,vbw=280;
  tft.fillRect(vbx,vby,vbw,6,C_DKGRAY);feedAudio();
  tft.fillRect(vbx,vby,vbw*volumeStep/20,6,accent);feedAudio();
  tft.setTextSize(1);tft.setTextColor(C_LTGRAY,C_BG);tft.setCursor(8,232);tft.print("2/8:Nav 5:Toggle 1/3:Vol *:Back");feedAudio();
}

void navTo(Screen s){prevScreen=screen;screen=s;needRedraw=true;}
void goBack(){screen=prevScreen;prevScreen=SCR_MENU;needRedraw=true;}
void drawScreen(){switch(screen){case SCR_SPLASH:drawSplash();break;case SCR_MENU:drawMenu();break;case SCR_LIBRARY:drawLibrary();break;case SCR_NOWPLAYING:drawNowPlaying();break;case SCR_PLAYLISTS:drawPlaylists();break;case SCR_SETTINGS:drawSettings();break;}}

// ============================== input (button mashing simulator) ==============================
void openLibraryAll(){viewStart=0;viewEnd=songCount;if(libSel<viewStart||libSel>=viewEnd)libSel=viewStart;libScroll=max(viewStart,min(libSel,viewEnd-LIB_VIS));navTo(SCR_LIBRARY);}
void openPlaylist(int p){if(p<0||p>=playlistCount)return;viewStart=playlists[p].startIdx;viewEnd=viewStart+playlists[p].count;libSel=viewStart;libScroll=viewStart;navTo(SCR_LIBRARY);}

void handleMenuInput(char k){
  const int VIS=4;
  switch(k){
    case '2':if(menuSel>0){menuSel--;if(menuSel<menuScroll)menuScroll=menuSel;needRedraw=true;}break;
    case '8':if(menuSel<menuCount-1){menuSel++;if(menuSel>=menuScroll+VIS)menuScroll=menuSel-VIS+1;needRedraw=true;}break;
    case '5':case 'A':switch(menuSel){case 0:navTo(SCR_NOWPLAYING);break;case 1:openLibraryAll();break;case 2:navTo(SCR_PLAYLISTS);break;case 3:navTo(SCR_SETTINGS);break;case 4:runGames();break;}break;
    case '#':navTo(SCR_NOWPLAYING);break;
  }
}

void handleLibInput(char k){int old=libSel;switch(k){case '2':if(libSel>viewStart){libSel--;if(libSel<libScroll){libScroll=libSel;needRedraw=true;}else{drawLibRow(old);drawLibRow(libSel);}}break;case '8':if(libSel<viewEnd-1){libSel++;if(libSel>=libScroll+LIB_VIS){libScroll=libSel-LIB_VIS+1;needRedraw=true;}else{drawLibRow(old);drawLibRow(libSel);}}break;case '5':case 'A':if(viewEnd>viewStart){playSong(libSel);navTo(SCR_NOWPLAYING);}break;case '*':navTo(SCR_MENU);break;case '#':navTo(SCR_NOWPLAYING);break;}}

void handleNPInput(char k){switch(k){case '5':togglePause();break;case '4':prevSong();break;case '6':nextSong();break;case '2':case '3':if(volumeStep<20){volumeStep++;if(audioOut)audioOut->SetGain(VOL_FLOAT);needRedraw=true;}break;case '8':case '1':if(volumeStep>0){volumeStep--;if(audioOut)audioOut->SetGain(VOL_FLOAT);needRedraw=true;}break;case '7':shuffleOn=!shuffleOn;needRedraw=true;break;case '9':repeatOn=!repeatOn;needRedraw=true;break;case '*':goBack();break;case '0':stopPlay();needRedraw=true;break;}}

void handleSettInput(char k){switch(k){case '2':if(settSel>0){settSel--;needRedraw=true;}break;case '8':if(settSel<settCount-1){settSel++;needRedraw=true;}break;case '5':case 'A':if(settSel==0)shuffleOn=!shuffleOn;else if(settSel==1)repeatOn=!repeatOn;else if(settSel==2)cycleTheme();needRedraw=true;break;case '3':if(volumeStep<20){volumeStep++;if(audioOut)audioOut->SetGain(VOL_FLOAT);needRedraw=true;}break;case '1':if(volumeStep>0){volumeStep--;if(audioOut)audioOut->SetGain(VOL_FLOAT);needRedraw=true;}break;case '*':navTo(SCR_MENU);break;case '#':navTo(SCR_NOWPLAYING);break;}}

void handlePlInput(char k){switch(k){case '2':if(plSel>0){plSel--;if(plSel<plScroll)plScroll=plSel;needRedraw=true;}break;case '8':if(plSel<playlistCount-1){plSel++;if(plSel>=plScroll+PL_VIS)plScroll=plSel-PL_VIS+1;needRedraw=true;}break;case '5':case 'A':if(playlistCount>0)openPlaylist(plSel);break;case '*':navTo(SCR_MENU);break;case '#':navTo(SCR_NOWPLAYING);break;}}

void handleInput(){char k=getKey();if(!k)return;switch(screen){case SCR_MENU:handleMenuInput(k);break;case SCR_LIBRARY:handleLibInput(k);break;case SCR_NOWPLAYING:handleNPInput(k);break;case SCR_PLAYLISTS:handlePlInput(k);break;case SCR_SETTINGS:handleSettInput(k);break;default:break;}}

// ============================== GAMES (because what else do you do with an esp32) ==============================
// connect a passive buzzer to GPIO 0 for sound. if you don't have one, games still work, just silently judging you.
#define BUZZER_PIN 0

// note frequencies. if you took piano lessons this will feel nostalgic.
#define _C4 262
#define _D4 294
#define _E4 330
#define _F4 349
#define _G4 392
#define _A4 440
#define _B4 494
#define _C5 523
#define _D5 587
#define _E5 659
#define _F5 698
#define _G5 784
#define _A5 880
#define _C6 1047
#define _R  0  // rest

// non-blocking melody player. one note at a time, loops forever.
const MNote *gMel=nullptr; int gMelLen=0,gMelIdx=0; unsigned long gMelNext=0;
void melStart(const MNote*m,int len){gMel=m;gMelLen=len;gMelIdx=0;gMelNext=0;}
void melStop(){noTone(BUZZER_PIN);gMel=nullptr;}
void melTick(){
  if(!gMel||millis()<gMelNext)return;
  if(gMelIdx>=gMelLen)gMelIdx=0;
  if(gMel[gMelIdx].freq)tone(BUZZER_PIN,gMel[gMelIdx].freq,gMel[gMelIdx].ms);
  else noTone(BUZZER_PIN);
  gMelNext=millis()+gMel[gMelIdx].ms;
  gMelIdx++;
}

// ---- melodies ----
// Korobeiniki. you know this one.
const MNote melTetris[]={
  {_E5,125},{_B4,62},{_C5,62},{_D5,125},{_C5,62},{_B4,62},
  {_A4,125},{_A4,62},{_C5,62},{_E5,125},{_D5,62},{_C5,62},
  {_B4,187},{_C5,62},{_D5,125},{_E5,125},{_C5,125},{_A4,125},{_A4,250},{_R,62},
  {_D5,125},{_F5,62},{_A5,125},{_G5,62},{_F5,62},
  {_E5,187},{_C5,62},{_E5,125},{_D5,62},{_C5,62},{_B4,250}
};
const MNote melSnake[]={
  {_C5,120},{_E5,120},{_G5,120},{_C6,240},{_R,60},
  {_G5,120},{_E5,120},{_C5,240},{_R,120}
};
const MNote melFlappy[]={
  {_G5,100},{_E5,100},{_C5,100},{_E5,100},{_G5,200},{_R,80},
  {_A5,100},{_G5,100},{_E5,100},{_G5,200},{_R,200}
};
const MNote melInvaders[]={
  {220,80},{_R,40},{220,80},{_R,40},{330,160},{_R,40},
  {277,80},{_R,40},{277,80},{_R,40},{415,160},{_R,80},
  {220,80},{_R,40},{330,80},{_R,40},{415,160},{_R,120}
};
const MNote melRacing[]={
  {_E5,80},{_R,40},{_E5,80},{_R,40},{_E5,80},{_R,40},
  {_C5,80},{_E5,160},{_G5,160},{_R,120},{_G4,200},{_R,200}
};

// ---- shared game helpers ----
void gameHUD(const char*title,int score){
  tft.fillRect(0,0,320,14,C_DKGRAY);
  tft.setTextSize(1);tft.setTextColor(accent,C_DKGRAY);tft.setCursor(4,4);tft.print(title);
  char s[16];sprintf(s,"Score:%d",score);drawRight(s,316,4,1,C_WHITE,C_DKGRAY);
}
void hudScore(int score){
  char s[16];sprintf(s,"Score:%d",score);
  tft.fillRect(160,3,155,10,C_DKGRAY);drawRight(s,316,4,1,C_WHITE,C_DKGRAY);
}
bool gameOverPrompt(const char*name,int score){
  melStop();tft.fillScreen(C_BG);
  drawCenter("GAME OVER",60,3,C_RED,C_BG);drawCenter(name,100,2,accent,C_BG);
  char s[24];sprintf(s,"Score: %d",score);drawCenter(s,132,2,C_WHITE,C_BG);
  drawCenter("5:Play Again  *:Quit",200,1,C_LTGRAY,C_BG);
  tone(BUZZER_PIN,494,180);delay(200);tone(BUZZER_PIN,440,180);delay(200);
  tone(BUZZER_PIN,392,400);delay(450);noTone(BUZZER_PIN);
  char k=0;while(k!='5'&&k!='*'){k=scanKeypad();delay(30);}return k=='5';
}

// ========================================= SNAKE =========================================
void playSnake(){
  const int COLS=20,ROWS=13,CS=12,OX=10,OY=16;
  uint8_t board[COLS][ROWS];
  int8_t hx[260],hy[260];
  bool again=true;
  while(again){
    again=false;
    memset(board,0,sizeof(board));
    int len=4,dx=1,dy=0,score=0,speed=220;
    for(int i=0;i<len;i++){hx[i]=10-i;hy[i]=6;board[hx[i]][hy[i]]=1;}
    int fx,fy;do{fx=random(COLS);fy=random(ROWS);}while(board[fx][fy]);
    tft.fillScreen(C_BG);
    tft.drawRect(OX-1,OY-1,COLS*CS+2,ROWS*CS+2,C_LTGRAY);
    tft.fillRect(fx*CS+OX,fy*CS+OY,CS-1,CS-1,accent);
    for(int i=0;i<len;i++)tft.fillRect(hx[i]*CS+OX,hy[i]*CS+OY,CS-1,CS-1,i==0?C_WHITE:accent);
    gameHUD("SNAKE",score);
    melStart(melSnake,sizeof(melSnake)/sizeof(MNote));
    unsigned long lastMove=millis();bool dead=false;
    while(!dead){
      melTick();
      char k=scanKeypad();
      if(k){
        if(k=='*'){melStop();return;}
        if(k=='6'&&dx!=1){dx=-1;dy=0;}if(k=='4'&&dx!=-1){dx=1;dy=0;}
        if(k=='2'&&dy!=1){dx=0;dy=-1;}if(k=='8'&&dy!=-1){dx=0;dy=1;}
        while(scanKeypad())delay(5);
      }
      if(millis()-lastMove<(unsigned long)speed)continue;
      lastMove=millis();
      int nx=hx[0]+dx,ny=hy[0]+dy;
      if(nx<0||nx>=COLS||ny<0||ny>=ROWS||board[nx][ny]){dead=true;break;}
      bool ate=(nx==fx&&ny==fy);
      if(!ate){
        tft.fillRect(hx[len-1]*CS+OX,hy[len-1]*CS+OY,CS-1,CS-1,C_BG);
        board[hx[len-1]][hy[len-1]]=0;
        for(int i=len-1;i>0;i--){hx[i]=hx[i-1];hy[i]=hy[i-1];}
      } else {
        for(int i=min(len,259);i>0;i--){hx[i]=hx[i-1];hy[i]=hy[i-1];}
        len++;score+=10;if(speed>80)speed-=3;
        do{fx=random(COLS);fy=random(ROWS);}while(board[fx][fy]);
        tft.fillRect(fx*CS+OX,fy*CS+OY,CS-1,CS-1,accent);
        tone(BUZZER_PIN,1047,50);hudScore(score);
      }
      if(len>1)tft.fillRect(hx[1]*CS+OX,hy[1]*CS+OY,CS-1,CS-1,accent);
      hx[0]=nx;hy[0]=ny;board[nx][ny]=1;
      tft.fillRect(nx*CS+OX,ny*CS+OY,CS-1,CS-1,C_WHITE);
    }
    again=gameOverPrompt("SNAKE",score);
  }
}

// ========================================= TETRIS =========================================
// piece cell offsets [type][rotation][cell]{col,row} — spawn at px=3,py=0
const int8_t PCELLS[7][4][4][2]={
  {{{0,1},{1,1},{2,1},{3,1}},{{2,0},{2,1},{2,2},{2,3}},{{0,2},{1,2},{2,2},{3,2}},{{1,0},{1,1},{1,2},{1,3}}}, // I
  {{{1,0},{2,0},{1,1},{2,1}},{{1,0},{2,0},{1,1},{2,1}},{{1,0},{2,0},{1,1},{2,1}},{{1,0},{2,0},{1,1},{2,1}}}, // O
  {{{0,0},{1,0},{2,0},{1,1}},{{1,0},{1,1},{2,1},{1,2}},{{1,0},{0,1},{1,1},{2,1}},{{1,0},{0,1},{1,1},{1,2}}}, // T
  {{{1,0},{2,0},{0,1},{1,1}},{{1,0},{1,1},{2,1},{2,2}},{{1,1},{2,1},{0,2},{1,2}},{{0,0},{0,1},{1,1},{1,2}}}, // S
  {{{0,0},{1,0},{1,1},{2,1}},{{2,0},{1,1},{2,1},{1,2}},{{0,1},{1,1},{1,2},{2,2}},{{1,0},{0,1},{1,1},{0,2}}}, // Z
  {{{0,0},{0,1},{1,1},{2,1}},{{1,0},{2,0},{1,1},{1,2}},{{0,1},{1,1},{2,1},{2,2}},{{1,0},{1,1},{0,2},{1,2}}}, // J
  {{{2,0},{0,1},{1,1},{2,1}},{{1,0},{1,1},{1,2},{2,2}},{{0,1},{1,1},{2,1},{0,2}},{{0,0},{1,0},{1,1},{1,2}}}, // L
};
const uint16_t PCOLORS[7]={0x07FF,0xFFE0,0xF81F,0x07E0,0xF800,0xFD20,0x001F};

void playTetris(){
  const int FC=10,FR=20,CS=11,OX=60,OY=10;
  uint8_t board[FC][FR],bclr[FC][FR];
  bool again=true;
  while(again){
    again=false;
    memset(board,0,sizeof(board));memset(bclr,0,sizeof(bclr));
    int px=3,py=0,pt=random(7),pr=0,score=0,lines=0,dropMs=550;bool running=true;
    tft.fillScreen(C_BG);tft.drawRect(OX-1,OY-1,FC*CS+2,FR*CS+2,C_LTGRAY);
    tft.setTextSize(1);tft.setTextColor(C_GRAY,C_BG);
    tft.setCursor(OX+FC*CS+6,OY+20);tft.print("LINES");
    tft.setCursor(OX+FC*CS+6,OY+50);tft.print("SCORE");
    gameHUD("TETRIS",score);
    melStart(melTetris,sizeof(melTetris)/sizeof(MNote));
    unsigned long lastDrop=millis();

    auto fits=[&](int npx,int npy,int npr)->bool{
      for(int i=0;i<4;i++){
        int c=npx+PCELLS[pt][npr][i][0],r=npy+PCELLS[pt][npr][i][1];
        if(c<0||c>=FC||r<0||r>=FR||board[c][r])return false;
      }return true;
    };
    auto drawPc=[&](uint16_t col){
      for(int i=0;i<4;i++){
        int c=px+PCELLS[pt][pr][i][0],r=py+PCELLS[pt][pr][i][1];
        if(c>=0&&c<FC&&r>=0&&r<FR)tft.fillRect(OX+c*CS,OY+r*CS,CS-1,CS-1,col);
      }
    };
    auto lockPc=[&](){
      for(int i=0;i<4;i++){
        int c=px+PCELLS[pt][pr][i][0],r=py+PCELLS[pt][pr][i][1];
        if(c>=0&&c<FC&&r>=0&&r<FR){
          board[c][r]=1;bclr[c][r]=(uint8_t)(pt+1);
          tft.fillRect(OX+c*CS,OY+r*CS,CS-1,CS-1,PCOLORS[pt]);
        }
      }
      int cleared=0;
      for(int r=FR-1;r>=0;r--){
        bool full=true;for(int c=0;c<FC;c++)if(!board[c][r]){full=false;break;}
        if(!full)continue;cleared++;
        for(int rr=r;rr>0;rr--)for(int c=0;c<FC;c++){board[c][rr]=board[c][rr-1];bclr[c][rr]=bclr[c][rr-1];}
        for(int c=0;c<FC;c++){board[c][0]=0;bclr[c][0]=0;}r++;
      }
      if(cleared){
        for(int r=0;r<FR;r++)for(int c=0;c<FC;c++)
          tft.fillRect(OX+c*CS,OY+r*CS,CS-1,CS-1,board[c][r]?PCOLORS[bclr[c][r]-1]:C_BG);
        static const int pts[]={0,100,300,500,800};
        score+=pts[min(cleared,4)];lines+=cleared;
        if(dropMs>100)dropMs=max(100,550-lines*20);
        tone(BUZZER_PIN,1047,60);
        char s[8];
        tft.setTextSize(1);tft.setTextColor(C_WHITE,C_BG);
        sprintf(s,"%d",lines);tft.fillRect(OX+FC*CS+6,OY+30,55,10,C_BG);tft.setCursor(OX+FC*CS+6,OY+30);tft.print(s);
        sprintf(s,"%d",score);tft.fillRect(OX+FC*CS+6,OY+60,65,10,C_BG);tft.setCursor(OX+FC*CS+6,OY+60);tft.print(s);
        hudScore(score);
      }
      pt=random(7);pr=0;px=3;py=0;
      if(!fits(px,py,pr))running=false;
    };

    while(scanKeypad())delay(10); // flush '5' held from menu select
    drawPc(PCOLORS[pt]);
    while(running){
      melTick();
      char k=scanKeypad();
      if(k){
        if(k=='*'){melStop();return;}
        drawPc(C_BG);
        if(k=='6'&&fits(px-1,py,pr))px--;
        else if(k=='4'&&fits(px+1,py,pr))px++;
        else if(k=='8'){int nr=(pr+1)%4;if(fits(px,py,nr))pr=nr;}
        else if(k=='2'&&fits(px,py+1,pr)){py++;lastDrop=millis();}
        else if(k=='5'){while(fits(px,py+1,pr)){py++;score+=2;}lockPc();if(running)drawPc(PCOLORS[pt]);while(scanKeypad())delay(5);continue;}
        drawPc(PCOLORS[pt]);while(scanKeypad())delay(5);
      }
      if(millis()-lastDrop>(unsigned long)dropMs){
        lastDrop=millis();drawPc(C_BG);
        if(fits(px,py+1,pr)){py++;}else{lockPc();if(running)drawPc(PCOLORS[pt]);continue;}
        drawPc(PCOLORS[pt]);
      }
    }
    again=gameOverPrompt("TETRIS",score);
  }
}

// ========================================= FLAPPY BIRD =========================================
void playFlappy(){
  const int BX=70,PW=22,GAP=52,GY=220;
  bool again=true;
  while(again){
    again=false;
    float by=120,bv=0;int score=0,pipes[3][2];
    for(int i=0;i<3;i++){pipes[i][0]=320+i*115;pipes[i][1]=50+random(100);}
    tft.fillScreen(0x04DF);tft.fillRect(0,GY,320,20,0x02A0);
    gameHUD("FLAPPY",score);drawCenter("Press 5 to start",130,1,C_WHITE,0x04DF);
    {char k=0;while(k!='5'&&k!='*'){k=scanKeypad();delay(30);}if(k=='*')return;}
    melStart(melFlappy,sizeof(melFlappy)/sizeof(MNote));
    unsigned long lastF=millis();bool dead=false;
    while(!dead){
      melTick();if(millis()-lastF<30)continue;lastF=millis();
      char k=scanKeypad();
      if(k=='*'){melStop();return;}
      if(k=='5'){bv=-4.0;tone(BUZZER_PIN,784,25);while(scanKeypad())delay(5);}
      int oby=(int)by;bv+=0.32;by+=bv;
      // erase at OLD position so ghost pixels don't trail
      tft.fillCircle(BX,oby,9,0x04DF);tft.fillRect(BX+2,oby-3,7,5,0x04DF);
      for(int i=0;i<3;i++){
        int ox=pipes[i][0];pipes[i][0]-=3;int nx=pipes[i][0],gy=pipes[i][1];
        tft.fillRect(ox+PW,14,4,GY-14,0x04DF);
        tft.fillRect(nx,14,PW,gy-14,0x0480);tft.fillRect(nx,gy+GAP,PW,GY-gy-GAP,0x0480);
        tft.drawRect(nx,14,PW,gy-14,0x02A0);tft.drawRect(nx,gy+GAP,PW,GY-gy-GAP,0x02A0);
        if(ox>BX&&nx<=BX){score++;tone(BUZZER_PIN,1047,40);hudScore(score);}
        if(pipes[i][0]+PW<0){pipes[i][0]=320;pipes[i][1]=50+random(100);}
      }
      tft.fillCircle(BX,(int)by,8,0xFFE0);
      tft.fillRect(BX+4,(int)by-2,6,4,0xFD20);
      tft.fillCircle(BX+3,(int)by-3,2,C_WHITE);tft.fillCircle(BX+4,(int)by-3,1,C_BG);
      if(by>GY-10||by<14){dead=true;break;}
      for(int i=0;i<3;i++){
        int nx=pipes[i][0],gy=pipes[i][1];
        if(BX+6>nx&&BX-6<nx+PW&&((int)by-8<gy||(int)by+8>gy+GAP)){dead=true;break;}
      }
    }
    again=gameOverPrompt("FLAPPY BIRD",score);
  }
}

// ========================================= SPACE INVADERS =========================================
void playSpaceInvaders(){
  const int RC=3,CC=8,AW=26,AH=13,AG=5;
  bool alive[RC][CC];int alienX,alienY,alienDx,alienSpeed,alienCount;
  int playerX,bulletX,bulletY,abx[2],aby[2],score;
  bool again=true;
  while(again){
    again=false;
    alienX=14;alienY=30;alienDx=1;alienSpeed=500;score=0;
    for(int r=0;r<RC;r++)for(int c=0;c<CC;c++)alive[r][c]=true;
    alienCount=RC*CC;bulletX=-1;bulletY=-1;abx[0]=abx[1]=-1;aby[0]=aby[1]=-1;playerX=150;
    tft.fillScreen(C_BG);
    for(int i=0;i<40;i++)tft.drawPixel(random(320),random(14,240),C_LTGRAY);

    auto drawAlien=[&](int r,int c,uint16_t col){
      int ax=alienX+c*(AW+AG),ay=alienY+r*(AH+AG);
      tft.fillRect(ax,ay,AW,AH,col);
      if(col!=C_BG){tft.fillRect(ax+1,ay+1,4,4,C_BG);tft.fillRect(ax+AW-5,ay+1,4,4,C_BG);tft.fillRect(ax+5,ay+AH-4,AW-10,3,C_BG);}
    };
    auto drawPlayer=[&](uint16_t col){
      tft.fillTriangle(playerX,208,playerX-12,226,playerX+12,226,col);
      tft.fillRect(playerX-3,203,6,10,col);
    };
    auto drawFleet=[&](){
      const uint16_t ac[RC]={0xF800,0xFD20,0x07E0};
      for(int r=0;r<RC;r++)for(int c=0;c<CC;c++)if(alive[r][c])drawAlien(r,c,ac[r]);
    };
    drawFleet();drawPlayer(accent);gameHUD("INVADERS",score);
    melStart(melInvaders,sizeof(melInvaders)/sizeof(MNote));
    while(scanKeypad())delay(10); // flush '5' held from menu select
    unsigned long lastAlien=millis(),lastFrame=millis();bool dead=false;

    while(!dead){
      melTick();
      unsigned long now=millis();if(now-lastFrame<30){delay(5);continue;}lastFrame=now;
      char k=scanKeypad();
      if(k){
        if(k=='*'){melStop();return;}
        if(k=='6'&&playerX>15){drawPlayer(C_BG);playerX-=8;drawPlayer(accent);}
        if(k=='4'&&playerX<305){drawPlayer(C_BG);playerX+=8;drawPlayer(accent);}
        if(k=='5'&&bulletX<0){bulletX=playerX;bulletY=202;tone(BUZZER_PIN,880,25);}
        while(scanKeypad())delay(5);
      }
      if(bulletX>=0){
        tft.drawFastVLine(bulletX,bulletY,6,C_BG);bulletY-=8;
        if(bulletY<14){bulletX=-1;}
        else{
          tft.drawFastVLine(bulletX,bulletY,6,C_WHITE);
          for(int r=0;r<RC&&bulletX>=0;r++)for(int c=0;c<CC;c++){
            if(!alive[r][c])continue;
            int ax=alienX+c*(AW+AG),ay=alienY+r*(AH+AG);
            if(bulletX>=ax&&bulletX<ax+AW&&bulletY>=ay&&bulletY<ay+AH){
              alive[r][c]=false;alienCount--;
              tft.drawFastVLine(bulletX,bulletY,6,C_BG);bulletX=-1;
              drawAlien(r,c,C_BG);score+=10*(RC-r);tone(BUZZER_PIN,440,50);hudScore(score);break;
            }
          }
        }
      }
      if(now-lastAlien>(unsigned long)alienSpeed){
        lastAlien=now;
        for(int r=0;r<RC;r++)for(int c=0;c<CC;c++)if(alive[r][c])drawAlien(r,c,C_BG);
        alienX+=alienDx*5;
        int minX=320,maxX=0;
        for(int r=0;r<RC;r++)for(int c=0;c<CC;c++){
          if(!alive[r][c])continue;
          int ax=alienX+c*(AW+AG);if(ax<minX)minX=ax;if(ax+AW>maxX)maxX=ax+AW;
        }
        if(maxX>316||minX<4){alienDx=-alienDx;alienY+=10;}
        if(alienY+RC*(AH+AG)>200){dead=true;break;}
        drawFleet();
        if(random(3)==0){
          int sl=abx[0]<0?0:abx[1]<0?1:-1;
          if(sl>=0){int sc2=random(CC);for(int r=RC-1;r>=0;r--)if(alive[r][sc2]){abx[sl]=alienX+sc2*(AW+AG)+AW/2;aby[sl]=alienY+r*(AH+AG)+AH;break;}}
        }
        if(alienSpeed>150)alienSpeed=max(150,500-score*2);
      }
      for(int i=0;i<2;i++){
        if(abx[i]<0)continue;
        tft.drawFastVLine(abx[i],aby[i],6,C_BG);aby[i]+=4;
        if(aby[i]>230){abx[i]=-1;continue;}
        tft.drawFastVLine(abx[i],aby[i],6,0xF800);
        if(abs(abx[i]-playerX)<12&&aby[i]>204){dead=true;break;}
      }
      if(alienCount==0){
        melStop();tft.fillScreen(C_BG);drawCenter("YOU WIN!!",80,3,accent,C_BG);
        char s[16];sprintf(s,"Score: %d",score);drawCenter(s,130,2,C_WHITE,C_BG);
        tone(BUZZER_PIN,659,120);delay(130);tone(BUZZER_PIN,784,120);delay(130);tone(BUZZER_PIN,1047,400);delay(500);
        drawCenter("5:Play Again  *:Quit",200,1,C_LTGRAY,C_BG);
        char k2=0;while(k2!='5'&&k2!='*'){k2=scanKeypad();delay(30);}
        if(k2=='5'){again=true;}return;
      }
    }
    again=gameOverPrompt("INVADERS",score);
  }
}

// ========================================= RACING =========================================
void playRacing(){
  const int RX=70,RW=180,LW=60,CW=28,CH=48,MAX_OBS=4,PY=190;
  int obsLane[MAX_OBS],obsY[MAX_OBS];bool obsOn[MAX_OBS];
  bool again=true;
  while(again){
    again=false;
    int playerLane=1,score=0,spd=4,scrollY=0;
    for(int i=0;i<MAX_OBS;i++)obsOn[i]=false;

    auto lx=[&](int l)->int{return RX+l*LW+LW/2;};

    // draw car with details — only call with real colors, not erase colors
    auto drawCar=[&](int cx,int cy,uint16_t col){
      tft.fillRoundRect(cx-CW/2,cy-CH/2,CW,CH,4,col);
      tft.fillRect(cx-CW/2+3,cy-CH/2+5,CW-6,10,0x3A9F);
      tft.fillRect(cx-CW/2+3,cy+CH/2-15,CW-6,10,0x3A9F);
      tft.fillRect(cx-CW/2-3,cy-10,5,10,0xFFE0);tft.fillRect(cx+CW/2-2,cy-10,5,10,0xFFE0);
      tft.fillRect(cx-CW/2-3,cy+4,5,10,0xFFE0);tft.fillRect(cx+CW/2-2,cy+4,5,10,0xFFE0);
    };

    // erase car slot and restore the two adjacent lane lines
    // wheels extend 3px left and 3px right of the body, so clear 4px outside for safety
    auto eraseCar=[&](int lane,int cy){
      int cx=lx(lane);
      tft.fillRect(cx-CW/2-4,cy-CH/2,CW+8,CH,C_DKGRAY);
      int y1=max(14,cy-CH/2),y2=min(239,cy+CH/2);
      if(y2>y1){
        tft.drawFastVLine(RX+lane*LW,y1,y2-y1,C_LTGRAY);
        tft.drawFastVLine(RX+(lane+1)*LW,y1,y2-y1,C_LTGRAY);
      }
    };

    // draw road background + lane lines (called on init and after reset)
    auto drawRoad=[&](){
      tft.fillRect(0,0,RX,240,0x0240);tft.fillRect(RX+RW,0,320-RX-RW,240,0x0240);
      tft.fillRect(RX,14,RW,226,C_DKGRAY);
      tft.drawFastVLine(RX+LW,14,226,C_LTGRAY);tft.drawFastVLine(RX+LW*2,14,226,C_LTGRAY);
    };

    tft.fillScreen(C_BG);
    drawRoad();
    gameHUD("RACING",score);
    drawCar(lx(playerLane),PY,accent);
    melStart(melRacing,sizeof(melRacing)/sizeof(MNote));
    unsigned long lastF=millis(),lastScore=millis();bool dead=false;

    while(!dead){
      melTick();
      unsigned long now=millis();if(now-lastF<33)continue;lastF=now;

      // input
      char k=scanKeypad();
      if(k){
        if(k=='*'){melStop();return;}
        int ol=playerLane;
        if((k=='6'||k=='2')&&playerLane>0)playerLane--;
        if((k=='4'||k=='8')&&playerLane<2)playerLane++;
        if(playerLane!=ol){
          eraseCar(ol,PY);
          drawCar(lx(playerLane),PY,accent);
          tone(BUZZER_PIN,330,40);
        }
        while(scanKeypad())delay(5);
      }

      // score / speed
      if(now-lastScore>600){lastScore=now;score++;if(score%8==0&&spd<14)spd++;hudScore(score);}

      // road scroll — skip the player car zone to avoid flicker
      scrollY=(scrollY+spd)%36;
      for(int y=scrollY;y<240;y+=36){
        if(y<14)continue;
        if(y>PY-CH/2-4&&y<PY+CH/2+4)continue;
        tft.drawFastHLine(RX+LW/2-10,y,20,C_LTGRAY);
        tft.drawFastHLine(RX+LW*3/2-10,y,20,C_LTGRAY);
        tft.drawFastHLine(RX+LW*5/2-10,y,20,C_LTGRAY);
        int py=y-spd;
        if(py>=14&&py<240&&!(py>PY-CH/2-4&&py<PY+CH/2+4)){
          tft.drawFastHLine(RX+LW/2-10,py,20,C_DKGRAY);
          tft.drawFastHLine(RX+LW*3/2-10,py,20,C_DKGRAY);
          tft.drawFastHLine(RX+LW*5/2-10,py,20,C_DKGRAY);
        }
      }

      // obstacles
      bool spawn=(random(20)==0);
      bool needCarRedraw=false;
      for(int i=0;i<MAX_OBS;i++){
        if(!obsOn[i]){if(spawn){obsLane[i]=random(3);obsY[i]=-CH;obsOn[i]=true;spawn=false;}continue;}
        int oy=obsY[i];
        eraseCar(obsLane[i],oy);
        // if this obstacle overlapped the player, flag a redraw
        if(obsLane[i]==playerLane&&abs(oy-PY)<CH)needCarRedraw=true;
        obsY[i]+=spd;
        if(obsY[i]>240+CH){obsOn[i]=false;continue;}
        drawCar(lx(obsLane[i]),obsY[i],0xF800);
        if(obsLane[i]==playerLane&&abs(obsY[i]-PY)<CH-8){dead=true;break;}
      }

      // only redraw player car when an obstacle corrupted its pixels
      if(needCarRedraw)drawCar(lx(playerLane),PY,accent);
    }
    again=gameOverPrompt("RACING",score);
  }
}

// ========================================= HEADS UP (animal guessing game) =========================================
void playHeadsUp(){
  const char* animals[] = {
    "DOG","CAT","ELEPHANT","GIRAFFE","LION","TIGER","BEAR","MONKEY",
    "PENGUIN","DOLPHIN","WHALE","EAGLE","OWL","SNAKE","FROG","TURTLE",
    "RABBIT","HORSE","COW","PIG","SHEEP","CHICKEN","DUCK","GOAT",
    "DEER","FOX","WOLF","ZEBRA","HIPPO","RHINO","PANDA","KOALA",
    "KANGAROO","OCTOPUS","SHARK","CRAB","BEE","ANT","BUTTERFLY","BAT",
    "HAMSTER","PARROT","SEAL","OTTER","MOOSE","RACCOON","SKUNK","HAWK",
    "SALMON","LOBSTER","SQUID","GORILLA","CHEETAH","CAMEL","LLAMA",
    "PEACOCK","FLAMINGO","TOUCAN","HEDGEHOG","FERRET"
  };
  const int ANIMAL_COUNT = 60;
  const int ROUND_TIME = 60;

  bool again = true;
  while(again){
    again = false;
    tft.fillScreen(C_BG);
    drawCenter("HEADS UP!",30,3,accent,C_BG);
    drawCenter("Animals Edition",70,2,C_WHITE,C_BG);
    drawCenter("Hold device on forehead",110,1,C_GRAY,C_BG);
    drawCenter("Friends give you clues!",125,1,C_GRAY,C_BG);
    drawCenter("5: CORRECT  0: SKIP",160,1,accent,C_BG);
    drawCenter("Press 5 to start",200,1,C_LTGRAY,C_BG);
    {char k=0;while(k!='5'&&k!='*'){k=scanKeypad();delay(30);}if(k=='*')return;}

    bool used[60];
    memset(used,0,sizeof(used));
    int score=0, skipped=0;
    unsigned long roundStart=millis();

    auto pickAnimal=[&]()->int{
      int tries=0;
      while(tries<200){
        int idx=random(ANIMAL_COUNT);
        if(!used[idx]){used[idx]=true;return idx;}
        tries++;
      }
      for(int i=0;i<ANIMAL_COUNT;i++)if(!used[i]){used[i]=true;return i;}
      memset(used,0,sizeof(used));
      return random(ANIMAL_COUNT);
    };

    int cur=pickAnimal();
    tft.fillScreen(C_BG);
    gameHUD("HEADS UP",score);

    tft.setTextSize(4);tft.setTextColor(C_WHITE,C_BG);
    int tw=strlen(animals[cur])*24;
    tft.setCursor(max(0,(320-tw)/2),90);tft.print(animals[cur]);

    char timeBuf[12];
    int lastSec=-1;
    bool timeUp=false;

    while(!timeUp){
      int elapsed=(millis()-roundStart)/1000;
      int remaining=ROUND_TIME-elapsed;
      if(remaining<=0){timeUp=true;break;}

      if(remaining!=lastSec){
        lastSec=remaining;
        sprintf(timeBuf,"%d",remaining);
        tft.fillRect(130,38,60,20,C_BG);
        uint16_t tcol=(remaining<=10)?C_RED:C_GRAY;
        drawCenter(timeBuf,40,2,tcol,C_BG);
        if(remaining<=5)tone(BUZZER_PIN,880,60);
      }

      drawCenter("5:Correct  0:Skip",210,1,C_LTGRAY,C_BG);

      char k=scanKeypad();
      if(k=='*'){return;}
      if(k=='5'){
        score++;
        tone(BUZZER_PIN,1047,60);
        tft.fillRect(0,60,320,100,C_BG);
        drawCenter("CORRECT!",90,3,accent,C_BG);
        hudScore(score);
        delay(400);
        cur=pickAnimal();
        tft.fillRect(0,60,320,100,C_BG);
        tw=strlen(animals[cur])*24;
        tft.setCursor(max(0,(320-tw)/2),90);
        tft.setTextSize(4);tft.setTextColor(C_WHITE,C_BG);
        tft.print(animals[cur]);
        while(scanKeypad())delay(5);
      }
      if(k=='0'){
        skipped++;
        tone(BUZZER_PIN,220,80);
        tft.fillRect(0,60,320,100,C_BG);
        drawCenter("SKIP!",90,3,C_RED,C_BG);
        delay(300);
        cur=pickAnimal();
        tft.fillRect(0,60,320,100,C_BG);
        tw=strlen(animals[cur])*24;
        tft.setCursor(max(0,(320-tw)/2),90);
        tft.setTextSize(4);tft.setTextColor(C_WHITE,C_BG);
        tft.print(animals[cur]);
        while(scanKeypad())delay(5);
      }
      delay(30);
    }

    melStop();tft.fillScreen(C_BG);
    drawCenter("TIME'S UP!",40,3,C_RED,C_BG);
    drawCenter("HEADS UP",75,2,accent,C_BG);
    char s1[24];sprintf(s1,"Correct: %d",score);drawCenter(s1,110,2,C_WHITE,C_BG);
    char s2[24];sprintf(s2,"Skipped: %d",skipped);drawCenter(s2,140,2,C_GRAY,C_BG);
    tone(BUZZER_PIN,523,150);delay(160);tone(BUZZER_PIN,659,150);delay(160);tone(BUZZER_PIN,784,300);delay(400);noTone(BUZZER_PIN);
    drawCenter("5:Play Again  *:Quit",200,1,C_LTGRAY,C_BG);
    char k=0;while(k!='5'&&k!='*'){k=scanKeypad();delay(30);}
    if(k=='5')again=true;
  }
}

// ========================================= DINO RUN (endless runner) =========================================
void playDino(){
  const int GY=200,DINO_W=20,DINO_H=24,DINO_X=40;
  const int CACT_W=10,CACT_H_MIN=18,CACT_H_MAX=32;
  const int BIRD_W=16,BIRD_H=10,BIRD_Y=160;
  const int MAX_OBS=4;
  const float GRAVITY=0.65,JUMP_VEL=-9.0;

  const MNote melDino[]={
    {_E5,100},{_G5,100},{_A5,200},{_R,80},
    {_G5,100},{_E5,100},{_D5,200},{_R,200}
  };

  bool again=true;
  while(again){
    again=false;
    float dinoY=GY-DINO_H,dinoVY=0;
    bool jumping=false,ducking=false;
    int score=0,speed=5,cloudX[3],cloudY[3];
    int obsX[MAX_OBS],obsH[MAX_OBS],obsType[MAX_OBS];
    bool obsOn[MAX_OBS];

    for(int i=0;i<3;i++){cloudX[i]=random(320);cloudY[i]=30+random(60);}
    for(int i=0;i<MAX_OBS;i++)obsOn[i]=false;

    tft.fillScreen(C_BG);
    tft.drawFastHLine(0,GY,320,C_LTGRAY);
    for(int i=0;i<3;i++){
      tft.fillRoundRect(cloudX[i],cloudY[i],30,8,3,C_DKGRAY);
    }
    gameHUD("DINO RUN",score);

    // draw starting dino
    int dy=(int)dinoY;
    tft.fillRect(DINO_X,dy,DINO_W,DINO_H,accent);
    tft.fillRect(DINO_X+DINO_W,dy,6,8,accent);         // head
    tft.fillRect(DINO_X+DINO_W+2,dy+1,3,2,C_BG);       // eye
    tft.fillRect(DINO_X-4,dy+DINO_H-8,4,8,accent);      // back leg
    tft.fillRect(DINO_X+DINO_W-6,dy+DINO_H-8,4,8,accent); // front leg
    tft.fillRect(DINO_X-8,dy+4,8,4,accent);              // tail

    drawCenter("Press 5 to start",130,1,C_GRAY,C_BG);
    {char k=0;while(k!='5'&&k!='*'){k=scanKeypad();delay(30);}if(k=='*')return;}
    tft.fillRect(0,120,320,20,C_BG);

    melStart(melDino,sizeof(melDino)/sizeof(MNote));
    unsigned long lastF=millis(),lastScore=millis();
    bool dead=false;
    int groundScroll=0,legFrame=0;

    while(!dead){
      melTick();
      unsigned long now=millis();
      if(now-lastF<28)continue;
      lastF=now;

      // input
      char k=scanKeypad();
      if(k){
        if(k=='*'){melStop();return;}
        if((k=='5'||k=='2')&&!jumping){
          jumping=true;dinoVY=JUMP_VEL;
          tone(BUZZER_PIN,600,40);
        }
        if(k=='8')ducking=true;
        while(scanKeypad())delay(5);
      } else {
        ducking=false;
      }

      // dino physics
      int oldDY=(int)dinoY;
      if(jumping){
        dinoVY+=GRAVITY;
        dinoY+=dinoVY;
        if(dinoY>=GY-DINO_H){
          dinoY=GY-DINO_H;dinoVY=0;jumping=false;
        }
      }
      dy=(int)dinoY;

      // erase old dino (full bounding box including head/tail/legs)
      tft.fillRect(DINO_X-8,oldDY,DINO_W+16,DINO_H+8,C_BG);

      // draw dino at new position
      int dh=ducking&&!jumping?DINO_H/2:DINO_H;
      int ddy=ducking&&!jumping?dy+DINO_H/2:dy;
      tft.fillRect(DINO_X,ddy,DINO_W,dh,accent);
      tft.fillRect(DINO_X+DINO_W,ddy,6,8,accent);
      tft.fillRect(DINO_X+DINO_W+2,ddy+1,3,2,C_BG);
      tft.fillRect(DINO_X-8,ddy+4,8,4,accent);
      legFrame++;
      if(legFrame%6<3){
        tft.fillRect(DINO_X-2,ddy+dh-8,4,8,accent);
        tft.fillRect(DINO_X+DINO_W-4,ddy+dh-6,4,6,accent);
      } else {
        tft.fillRect(DINO_X+2,ddy+dh-8,4,8,accent);
        tft.fillRect(DINO_X+DINO_W-8,ddy+dh-6,4,6,accent);
      }

      // ground line repair
      tft.drawFastHLine(0,GY,320,C_LTGRAY);

      // ground texture scroll
      groundScroll=(groundScroll+speed)%40;
      for(int x=(-groundScroll)%20;x<320;x+=20){
        if(x>=0)tft.drawFastHLine(x,GY+2,8,C_DKGRAY);
      }

      // clouds
      for(int i=0;i<3;i++){
        tft.fillRoundRect(cloudX[i],cloudY[i],30,8,3,C_BG);
        cloudX[i]-=1;
        if(cloudX[i]<-30){cloudX[i]=320+random(40);cloudY[i]=30+random(60);}
        tft.fillRoundRect(cloudX[i],cloudY[i],30,8,3,C_DKGRAY);
      }

      // score / speed
      if(now-lastScore>400){
        lastScore=now;score++;
        if(score%20==0&&speed<16)speed++;
        if(score%50==0)tone(BUZZER_PIN,1047,30);
        hudScore(score);
      }

      // obstacles
      bool spawn=(random(max(1,18-speed/2))==0);
      for(int i=0;i<MAX_OBS;i++){
        if(!obsOn[i]){
          if(spawn){
            obsX[i]=320+random(40);
            obsType[i]=(random(6)==0&&score>30)?1:0; // 1=bird, 0=cactus
            obsH[i]=(obsType[i]==0)?random(CACT_H_MIN,CACT_H_MAX+1):BIRD_H;
            obsOn[i]=true;spawn=false;
          }
          continue;
        }
        // erase old
        if(obsType[i]==0){
          tft.fillRect(obsX[i],GY-obsH[i],CACT_W,obsH[i],C_BG);
        } else {
          tft.fillRect(obsX[i],BIRD_Y,BIRD_W,BIRD_H,C_BG);
        }
        obsX[i]-=speed;
        if(obsX[i]<-20){obsOn[i]=false;continue;}
        // draw new
        if(obsType[i]==0){
          tft.fillRect(obsX[i],GY-obsH[i],CACT_W,obsH[i],0x0480);
          tft.fillRect(obsX[i]-4,GY-obsH[i]+6,4,4,0x0480);
          tft.fillRect(obsX[i]+CACT_W,GY-obsH[i]+10,4,4,0x0480);
        } else {
          tft.fillRect(obsX[i],BIRD_Y,BIRD_W,BIRD_H/2,C_GRAY);
          tft.fillRect(obsX[i]+2,BIRD_Y+BIRD_H/2,BIRD_W-4,BIRD_H/2,C_GRAY);
          tft.fillRect(obsX[i]+BIRD_W-3,BIRD_Y+2,3,2,C_WHITE);
        }

        // collision
        int dLeft=DINO_X-4, dRight=DINO_X+DINO_W+4;
        int dTop=ddy, dBot=ddy+dh;
        if(obsType[i]==0){
          int oLeft=obsX[i]-2,oRight=obsX[i]+CACT_W+2,oTop=GY-obsH[i];
          if(dRight>oLeft&&dLeft<oRight&&dBot>oTop){dead=true;break;}
        } else {
          int oLeft=obsX[i],oRight=obsX[i]+BIRD_W,oTop=BIRD_Y,oBot=BIRD_Y+BIRD_H;
          if(dRight>oLeft&&dLeft<oRight&&dBot>oTop&&dTop<oBot){dead=true;break;}
        }
      }
    }
    again=gameOverPrompt("DINO RUN",score);
  }
}

// ========================================= GAME MENU =========================================
const char* gNames[]={"Snake","Tetris","Flappy Bird","Space Invaders","Racing","Heads Up","Dino Run"};
const int gCount=7;
void drawGameMenu(int sel,int scroll){
  const int VIS=4,ITEM_H=38;
  tft.fillScreen(C_BG);
  tft.setTextSize(3);tft.setTextColor(accent,C_BG);tft.setCursor(10,8);tft.print("Games");
  tft.drawFastHLine(0,38,308,C_DKGRAY);
  int y=46;
  for(int i=scroll;i<min(gCount,scroll+VIS);i++){
    if(i==sel){tft.fillRoundRect(8,y,300,ITEM_H-4,4,accent);tft.setTextColor(C_BG,accent);}
    else tft.setTextColor(C_WHITE,C_BG);
    tft.setTextSize(2);tft.setCursor(20,y+10);tft.print(gNames[i]);y+=ITEM_H;
  }
  tft.fillRect(312,38,6,192,C_DKGRAY);
  if(gCount>VIS){int barH=192/gCount,barY=38+scroll*barH;tft.fillRect(312,barY,6,barH*VIS,accent);}
  tft.setTextSize(1);tft.setTextColor(C_LTGRAY,C_BG);tft.setCursor(8,232);
  tft.print("2/8:Scroll 5:Play *:Back  GPIO0=buzzer");
}
void runGames(){
  const int VIS=4;int sel=0,scroll=0;drawGameMenu(sel,scroll);
  while(true){
    char k=getKey();if(!k)continue;
    if(k=='2'&&sel>0){sel--;if(sel<scroll)scroll=sel;drawGameMenu(sel,scroll);}
    else if(k=='8'&&sel<gCount-1){sel++;if(sel>=scroll+VIS)scroll=sel-VIS+1;drawGameMenu(sel,scroll);}
    else if(k=='*'){needRedraw=true;return;}
    else if(k=='5'||k=='A'){
      switch(sel){
        case 0:playSnake();break;case 1:playTetris();break;
        case 2:playFlappy();break;case 3:playSpaceInvaders();break;case 4:playRacing();break;
        case 5:playHeadsUp();break;case 6:playDino();break;
      }
      drawGameMenu(sel,scroll);
    }
  }
}

// ============================== setup (the calm before the storm) ==============================
void setup() {
  Serial.begin(115200);delay(1000);
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0); // brownout detector can go cry about it
  Serial.println("\n=== Spotify Player ===");
  pinMode(TFT_BL,OUTPUT);digitalWrite(TFT_BL,HIGH);
  tft.begin();tft.setRotation(3);tft.fillScreen(C_BG);
  tft.setTextColor(accent);tft.setTextSize(2);tft.setCursor(20,100);tft.print("Loading...");

  SPI.begin(18,19,23,SD_CS);
  if(!SD.begin(SD_CS,SPI,25000000)){tft.fillScreen(C_BG);drawCenter("SD Card Failed!",80,2,C_RED,C_BG);while(1)delay(1000);}
  Serial.println("SD OK");
  loadTheme(); // grab our aesthetic before we draw anything

  tft.fillScreen(C_BG);drawCenter("Scanning music...",110,2,accent,C_BG);
  scanMusic();sortPlaylists();
  viewStart=0;viewEnd=songCount;
  playScopeStart=0;playScopeEnd=songCount;
  Serial.print(songCount);Serial.print(" songs in ");
  Serial.print(playlistCount);Serial.println(" playlists");

  // 32 DMA buffers = 93ms of "please don't stutter" insurance
  audioOut=new AudioOutputI2S(0, AudioOutputI2S::EXTERNAL_I2S, 32);
  audioOut->SetPinout(I2S_BCK,I2S_LRC,I2S_DIN);
  audioOut->SetGain(VOL_FLOAT);

  drawSplash();delay(2000);
  screen=SCR_MENU;needRedraw=true;
  Serial.println("Ready! (probably)");
}

// ============================== debug (trust issues) ==============================
unsigned long dbgLoopCount = 0;
unsigned long dbgLastReport = 0;
unsigned long dbgAudioUs = 0;
unsigned long dbgKeypadUs = 0;
unsigned long dbgDrawUs = 0;
unsigned long dbgLoopMax = 0;
unsigned long dbgAudioCalls = 0;

// ============================== loop (the hamster wheel) ==============================
void loop() {
  unsigned long loopStart = micros();

  // feed the audio beast first, everything else can wait
  if(playing&&gen){
    unsigned long aStart=micros();
    if(gen->isRunning()){
      while(micros()-aStart<20000){
        if(!gen->loop()){
          songEndedFlag=true;
          break;
        }
        dbgAudioCalls++;
      }
    } else {
      songEndedFlag=true;
    }
    dbgAudioUs+=micros()-aStart;
  }
  if(songEndedFlag){songEndedFlag=false;onSongEnd();}

  // refresh now playing every 5s so the progress bar actually progresses
  static unsigned long lastNPRefresh=0;
  if(screen==SCR_NOWPLAYING && (playing||paused) && millis()-lastNPRefresh>=5000){
    needRedraw=true; lastNPRefresh=millis();
  }

  // draw the screen if something changed (or if we feel like it)
  if(needRedraw){
    unsigned long t=micros();
    drawScreen();
    needRedraw=false;
    unsigned long dt=micros()-t;
    dbgDrawUs+=dt;
    Serial.print("DRAW: "); Serial.print(dt/1000); Serial.println("ms");
  }

  // check buttons every 50ms, not every loop (learned this one the hard way)
  static unsigned long lastKeyScan=0;
  if(millis()-lastKeyScan>=50){
    unsigned long t=micros();
    handleInput();
    dbgKeypadUs+=micros()-t;
    lastKeyScan=millis();
  }

  unsigned long loopTime=micros()-loopStart;
  if(loopTime>dbgLoopMax) dbgLoopMax=loopTime;
  dbgLoopCount++;

  // dump stats every 5s so we can pretend we know what's happening
  if(millis()-dbgLastReport>5000 && playing) {
    Serial.println("--- how are we doing? ---");
    Serial.print("Loops: "); Serial.println(dbgLoopCount);
    Serial.print("Loop max: "); Serial.print(dbgLoopMax/1000); Serial.println("ms");
    Serial.print("Audio calls: "); Serial.println(dbgAudioCalls);
    Serial.print("Audio time: "); Serial.print(dbgAudioUs/1000); Serial.println("ms total");
    Serial.print("Free heap: "); Serial.println(ESP.getFreeHeap());
    Serial.println("-------------------------");

    dbgLoopCount=0;dbgAudioUs=0;dbgAudioCalls=0;dbgKeypadUs=0;dbgDrawUs=0;
    dbgLoopMax=0;
    dbgLastReport=millis();
  }
}
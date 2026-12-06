// Kontrol Merkezi — fan eğrileri ve ayar dosyası
// Hem overlay (C++) hem arka plan modülü (C) tarafından kullanılır.
//
// GÜVENLİK: Hangi mod seçilirse seçilsin fan seviyesi asla KMFAN_GUVENLIK
// eğrisinin altına inmez. "Sabit %20" seçsen bile SoC 70°C'yi geçince fan
// en az %70'e, 76°C'de %100'e çıkar.
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KMFAN_TID        0x00FF00004B4D4346ULL
#define KMFAN_TID_STR    "00FF00004B4D4346"
#define KMFAN_FAN_KODU   0x3D000001u
#define KMFAN_AYAR       "sdmc:/config/kontrol-merkezi/fan.ini"
#define KMFAN_GUNLUK     "sdmc:/config/kontrol-merkezi/fan.log"
#define KMFAN_OYUN_AYAR  "sdmc:/config/kontrol-merkezi/fan-oyun.ini"  // TID=mod,sabit
#define KMFAN_MODUL      "sdmc:/atmosphere/contents/" KMFAN_TID_STR "/exefs.nsp"
#define KMFAN_BOOT_FLAG  "sdmc:/atmosphere/contents/" KMFAN_TID_STR "/flags/boot2.flag"

typedef enum {
    KMFAN_OTOMATIK = 0, // sistem yönetir, modül fana dokunmaz
    KMFAN_SESSIZ,
    KMFAN_DENGELI,
    KMFAN_SERIN,
    KMFAN_SABIT,
    KMFAN_MOD_SAYISI
} KmFanMod;

typedef struct { float sicaklik; float seviye; } KmFanNokta; // °C, 0..1
typedef struct { int mod; int sabitYuzde; } KmFanAyar;

static const KmFanNokta KMFAN_EGRI_SESSIZ[]  = { {45, 0.00f}, {55, 0.20f}, {65, 0.45f}, {72, 0.75f}, {78, 1.00f} };
static const KmFanNokta KMFAN_EGRI_DENGELI[] = { {40, 0.15f}, {50, 0.30f}, {60, 0.50f}, {68, 0.75f}, {75, 1.00f} };
static const KmFanNokta KMFAN_EGRI_SERIN[]   = { {35, 0.30f}, {45, 0.50f}, {55, 0.70f}, {62, 0.90f}, {68, 1.00f} };
static const KmFanNokta KMFAN_GUVENLIK[]     = { {55, 0.00f}, {62, 0.40f}, {70, 0.70f}, {76, 1.00f} };

#define KMFAN_ADET(a) ((int)(sizeof(a) / sizeof((a)[0])))

static inline float kmfanEgri(const KmFanNokta* n, int adet, float t) {
    if (t <= n[0].sicaklik) return n[0].seviye;
    for (int i = 0; i < adet - 1; ++i) {
        if (t <= n[i + 1].sicaklik) {
            const float oran = (t - n[i].sicaklik) / (n[i + 1].sicaklik - n[i].sicaklik);
            return n[i].seviye + oran * (n[i + 1].seviye - n[i].seviye);
        }
    }
    return n[adet - 1].seviye;
}

static inline float kmfanGuvenlik(float t) {
    return kmfanEgri(KMFAN_GUVENLIK, KMFAN_ADET(KMFAN_GUVENLIK), t);
}

static inline float kmfanSinirla(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

// Mod için ham hedef (güvenlik tabanı uygulanmadan). Otomatik modda -1.
static inline float kmfanHam(const KmFanAyar* a, float t) {
    switch (a->mod) {
        case KMFAN_SESSIZ:  return kmfanEgri(KMFAN_EGRI_SESSIZ,  KMFAN_ADET(KMFAN_EGRI_SESSIZ),  t);
        case KMFAN_DENGELI: return kmfanEgri(KMFAN_EGRI_DENGELI, KMFAN_ADET(KMFAN_EGRI_DENGELI), t);
        case KMFAN_SERIN:   return kmfanEgri(KMFAN_EGRI_SERIN,   KMFAN_ADET(KMFAN_EGRI_SERIN),   t);
        case KMFAN_SABIT:   return kmfanSinirla(a->sabitYuzde / 100.0f);
        default:            return -1.0f;
    }
}

// Uygulanacak son hedef: ham değer ile güvenlik tabanının büyüğü. Otomatik modda -1.
static inline float kmfanHedef(const KmFanAyar* a, float t) {
    const float ham = kmfanHam(a, t);
    if (ham < 0.0f) return -1.0f;
    const float taban = kmfanGuvenlik(t);
    return kmfanSinirla(ham > taban ? ham : taban);
}

static inline const char* kmfanModAdi(int m) {
    switch (m) {
        case KMFAN_OTOMATIK: return "Otomatik (sistem)";
        case KMFAN_SESSIZ:   return "Sessiz";
        case KMFAN_DENGELI:  return "Dengeli";
        case KMFAN_SERIN:    return "Serin";
        case KMFAN_SABIT:    return "Sabit hız";
        default:             return "?";
    }
}

static inline void kmfanVarsayilan(KmFanAyar* a) {
    a->mod = KMFAN_OTOMATIK;
    a->sabitYuzde = 60;
}

static inline void kmfanAyarOku(KmFanAyar* a) {
    kmfanVarsayilan(a);
    FILE* f = fopen(KMFAN_AYAR, "r");
    if (!f) return;
    char satir[64];
    while (fgets(satir, sizeof(satir), f)) {
        char* eq = strchr(satir, '=');
        if (!eq) continue;
        *eq = '\0';
        const long v = strtol(eq + 1, NULL, 10);
        if (!strcmp(satir, "mod") && v >= 0 && v < KMFAN_MOD_SAYISI) a->mod = (int)v;
        else if (!strcmp(satir, "sabit") && v >= 0 && v <= 100) a->sabitYuzde = (int)v;
    }
    fclose(f);
}

static inline int kmfanAyarYaz(const KmFanAyar* a) {
    FILE* f = fopen(KMFAN_AYAR, "w");
    if (!f) return 0;
    fprintf(f, "[fan]\nmod=%d\nsabit=%d\n", a->mod, a->sabitYuzde);
    fclose(f);
    return 1;
}


// ─── Oyuna özel fan modu ─────────────────────────────────────────────────────
// fan-oyun.ini satırları: "0100ABCD12340000=2,60" (mod, sabit yüzde).
// Listede olmayan oyunlar genel ayarı kullanır.
static inline int kmfanOyunOku(uint64_t tid, KmFanAyar* out) {
    if (!tid) return 0;
    FILE* f = fopen(KMFAN_OYUN_AYAR, "r");
    if (!f) return 0;
    char satir[64];
    int bulundu = 0;
    while (!bulundu && fgets(satir, sizeof(satir), f)) {
        char* eq = strchr(satir, '=');
        if (!eq || eq - satir != 16) continue;
        *eq = '\0';
        if (strtoull(satir, NULL, 16) != tid) continue;
        char* virgul = NULL;
        const long mod = strtol(eq + 1, &virgul, 10);
        const long sabit = (virgul && *virgul == ',') ? strtol(virgul + 1, NULL, 10) : 60;
        if (mod >= 0 && mod < KMFAN_MOD_SAYISI) {
            out->mod = (int)mod;
            out->sabitYuzde = (sabit >= 0 && sabit <= 100) ? (int)sabit : 60;
            bulundu = 1;
        }
    }
    fclose(f);
    return bulundu;
}

// mod < 0: oyunu listeden çıkar (genel ayara döner)
static inline int kmfanOyunYaz(uint64_t tid, int mod, int sabit) {
    char satirlar[64][40];
    int n = 0;
    FILE* f = fopen(KMFAN_OYUN_AYAR, "r");
    if (f) {
        char satir[64];
        while (n < 63 && fgets(satir, sizeof(satir), f)) {
            if (strlen(satir) < 18 || satir[16] != '=') continue;
            char t[17];
            memcpy(t, satir, 16); t[16] = '\0';
            if (strtoull(t, NULL, 16) == tid) continue;
            satir[strcspn(satir, "\r\n")] = '\0';
            snprintf(satirlar[n++], sizeof(satirlar[0]), "%.39s", satir);
        }
        fclose(f);
    }
    if (mod >= 0) snprintf(satirlar[n++], sizeof(satirlar[0]), "%016llX=%d,%d", (unsigned long long)tid, mod, sabit);
    f = fopen(KMFAN_OYUN_AYAR, "w");
    if (!f) return 0;
    for (int i = 0; i < n; ++i) fprintf(f, "%s\n", satirlar[i]);
    fclose(f);
    return 1;
}

static inline int kmfanOyunSayisi(void) {
    FILE* f = fopen(KMFAN_OYUN_AYAR, "r");
    if (!f) return 0;
    char satir[64];
    int n = 0;
    while (fgets(satir, sizeof(satir), f)) if (strlen(satir) >= 18 && satir[16] == '=') ++n;
    fclose(f);
    return n;
}

#ifdef __cplusplus
}
#endif

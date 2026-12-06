// Kontrol Merkezi — "Nintendo kalkanı": ban riskini azaltan ayarlar yerinde mi?
// Overlay ve km-ag birlikte kullanır. Sadece SD'deki dosyalara bakar; emuMMC'de
// olup olmadığını ve internet durumunu çağıran verir (spl / nifm).
//
// Atmosphère'in hosts seçimi (ams_mitm dns_mitm):
//   emuMMC:  hosts/emummc_XXXX.txt → hosts/emummc.txt → hosts/default.txt
//   sysMMC:  hosts/sysmmc.txt → hosts/default.txt
#pragma once

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef KM_KOK
#define KM_KOK "sdmc:"
#endif

#define KALKAN_HOSTS_DIZIN KM_KOK "/atmosphere/hosts"
#define KALKAN_AYAR        KM_KOK "/atmosphere/config/system_settings.ini"

typedef struct {
    int  emummc;        // 1 = emuMMC'de (çağıran doldurur)
    int  internet;      // 1 = internete bağlı (çağıran doldurur)
    int  dnsKapali;     // system_settings.ini'de dns_mitm kapatılmış
    int  engelSayisi;   // Nintendo adreslerini engelleyen satır sayısı
    int  joker;         // "*nintendo*" gibi joker engel var
    char hostsDosya[48];// kullanılan hosts dosyası ("" = yok)
    int  seviye;        // 0 = güvende, 1 = dikkat, 2 = tehlike
    char ozet[64];      // tek satırlık durum
} KmKalkan;

// Satır "127.0.0.1 xxx.nintendo.net" gibi bir engel mi?
static inline int kalkanEngelSatiri(const char* s, int* joker) {
    while (*s == ' ' || *s == '\t') ++s;
    if (*s == '#' || *s == '\0') return 0;
    if (strncmp(s, "127.0.0.1", 9) && strncmp(s, "0.0.0.0", 7)) return 0;
    while (*s && *s != ' ' && *s != '\t') ++s;       // IP'yi geç
    while (*s == ' ' || *s == '\t') ++s;
    const char* ad = s;
    while (*s && *s != ' ' && *s != '\t' && *s != '#' && *s != '\r' && *s != '\n') ++s;
    char host[128];
    size_t n = (size_t)(s - ad);
    if (n == 0 || n >= sizeof(host)) return 0;
    memcpy(host, ad, n);
    host[n] = '\0';
    for (char* p = host; *p; ++p) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    if (!strstr(host, "nintendo")) return 0;
    if (strchr(host, '*')) *joker = 1;
    return 1;
}

static inline int kalkanDosyaVar(const char* yol) {
    FILE* f = fopen(yol, "r");
    if (!f) return 0;
    fclose(f);
    return 1;
}

static inline void kalkanHostsSec(int emummc, char* ad, size_t maks) {
    char yol[160];
    ad[0] = '\0';
    if (emummc) {
        // emummc_XXXX.txt: kimliği bilmiyoruz; klasörde tek bir tane varsa o
        DIR* d = opendir(KALKAN_HOSTS_DIZIN);
        if (d) {
            struct dirent* e;
            while ((e = readdir(d)) != NULL) {
                if (!strncasecmp(e->d_name, "emummc_", 7) && strlen(e->d_name) == 15) {
                    snprintf(ad, maks, "%s", e->d_name);
                    break;
                }
            }
            closedir(d);
            if (ad[0]) return;
        }
        snprintf(yol, sizeof(yol), "%s/emummc.txt", KALKAN_HOSTS_DIZIN);
        if (kalkanDosyaVar(yol)) { snprintf(ad, maks, "emummc.txt"); return; }
    } else {
        snprintf(yol, sizeof(yol), "%s/sysmmc.txt", KALKAN_HOSTS_DIZIN);
        if (kalkanDosyaVar(yol)) { snprintf(ad, maks, "sysmmc.txt"); return; }
    }
    snprintf(yol, sizeof(yol), "%s/default.txt", KALKAN_HOSTS_DIZIN);
    if (kalkanDosyaVar(yol)) snprintf(ad, maks, "default.txt");
}

// emummc ve internet alanları doldurulmuş olarak çağrılır
static inline void kalkanDegerlendir(KmKalkan* k) {
    k->dnsKapali = 0;
    k->engelSayisi = 0;
    k->joker = 0;
    kalkanHostsSec(k->emummc, k->hostsDosya, sizeof(k->hostsDosya));

    char satir[256];
    if (k->hostsDosya[0]) {
        char yol[160];
        snprintf(yol, sizeof(yol), "%s/%s", KALKAN_HOSTS_DIZIN, k->hostsDosya);
        FILE* f = fopen(yol, "r");
        if (f) {
            while (fgets(satir, sizeof(satir), f)) k->engelSayisi += kalkanEngelSatiri(satir, &k->joker);
            fclose(f);
        }
    }
    FILE* f = fopen(KALKAN_AYAR, "r");
    if (f) {
        while (fgets(satir, sizeof(satir), f)) {
            char* p = satir;
            while (*p == ' ' || *p == '\t') ++p;
            if (*p == ';' || *p == '#') continue;
            if (!strncasecmp(p, "enable_dns_mitm", 15)) {
                const char* v = strchr(p, '!');
                if (v && strtol(v + 1, NULL, 0) == 0) k->dnsKapali = 1; // "u8!0x0"
            }
        }
        fclose(f);
    }

    const int engelli = !k->dnsKapali && (k->joker || k->engelSayisi >= 5);
    if (!k->emummc) {
        k->seviye = 2;
        snprintf(k->ozet, sizeof(k->ozet), "sysMMC'de CFW: çevrimdışı kal");
    } else if (!engelli && k->internet) {
        k->seviye = 2;
        snprintf(k->ozet, sizeof(k->ozet), "İnternet açık, Nintendo engelli değil");
    } else if (!engelli) {
        k->seviye = 1;
        snprintf(k->ozet, sizeof(k->ozet), "Nintendo engelli değil (çevrimdışı)");
    } else {
        k->seviye = 0;
        snprintf(k->ozet, sizeof(k->ozet), "Güvende: emuMMC + Nintendo engelli");
    }
}

#ifdef __cplusplus
}
#endif

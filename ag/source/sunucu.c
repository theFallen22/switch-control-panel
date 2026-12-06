// km-ag — Kontrol Merkezi Mac bağlantısı: küçük, PIN korumalı HTTP sunucusu.
//
// Güvenlik kuralları:
//  * Sunucu varsayılan olarak KAPALI; overlay'den açılır. Açıkken bile her veri
//    isteği geçerli oturum çerezi ister. Çerez sadece doğru PIN ile alınır.
//  * 5 yanlış PIN → 60 sn kilit. PIN değişince eski oturumlar geçersiz olur.
//  * Yollar normalize edilir; ".." ile SD kökünün dışına çıkılamaz.
//  * /Nintendo, /bootloader ve Atmosphère'in çekirdek dosyalarına yazılamaz
//    (sadece /Nintendo/Album'den silinebilir).
//  * SD'deki dosyalar asla text/html olarak sunulmaz (tarayıcıda kod çalışmaz).
//  * Hareketsiz kalırsa (varsayılan 30 dk) kendini kapatır.
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ag_ayar.h"
#include "kalkan.h"
#include "arayuz_html.h"
#include "platform.h"
#include "sunucu.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define BASLIK_MAKS   8192
#define TAMPON        65536
#define YOL_MAKS      768
#define TOKEN_UZ      32
#define ALBUM_MAKS    6000
#define JSON_MAKS     (1024 * 1024)
#define BEKLEME_MS    15000
#define DOSYA_MAKS    0xFFFFFFFFLL   // FAT32 dosya sınırı
#define OTURUM_SURE_SN (30 * 24 * 3600)  // "bu Mac'i hatırla": 30 gün
#define BEKLEYEN_MAKS 8                  // istek göndermemiş bağlantılar
#define BEKLEYEN_SURE 10000              // ms; boş bağlantı bu kadar bekletilir
#define MDNS_PORT     5353
#define MDNS_AD       "switch"           // http://switch.local

static char     g_baslik[BASLIK_MAKS + 1];
static char     g_tampon[TAMPON];
static char     g_token[TOKEN_UZ + 1];
static char     g_tokenPin[8];
static KmAgAyar g_ayar;
static int      g_yanlis = 0;
static uint64_t g_kilitBitis = 0;
static uint64_t g_sonEtkinlik = 0;
static int      g_sarjDurdu = 0;     // şarj sınırı: şarjı biz durdurduk

static void kalanSureler(const KmDurum* d, int* kalan, int* dolum);

typedef struct {
    char yontem[8];
    char rota[128];
    char sorgu[YOL_MAKS * 3];
    long long uzunluk;
    char cerez[256];
    size_t govdeBas, govdeUz; // g_baslik içinde başlıktan sonra gelen gövde baytları
} Istek;

// ─── Dinamik metin tamponu ───────────────────────────────────────────────────
typedef struct { char* b; size_t n, kap; int hata; } Yazi;

static void yEkle(Yazi* y, const char* s, size_t n) {
    if (y->hata) return;
    if (y->n + n + 1 > y->kap) {
        size_t yeni = y->kap ? y->kap * 2 : 4096;
        while (yeni < y->n + n + 1) yeni *= 2;
        if (yeni > JSON_MAKS) { y->hata = 1; return; }
        char* t = realloc(y->b, yeni);
        if (!t) { y->hata = 1; return; }
        y->b = t; y->kap = yeni;
    }
    memcpy(y->b + y->n, s, n);
    y->n += n;
    y->b[y->n] = '\0';
}

static void yYaz(Yazi* y, const char* fmt, ...) {
    char t[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t, sizeof(t), fmt, ap);
    va_end(ap);
    if (n > 0) yEkle(y, t, (size_t)n < sizeof(t) ? (size_t)n : sizeof(t) - 1);
}

static void yJson(Yazi* y, const char* s) {
    yEkle(y, "\"", 1);
    for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
        if (*p == '"' || *p == '\\') { char e[2] = { '\\', (char)*p }; yEkle(y, e, 2); }
        else if (*p < 0x20) yYaz(y, "\\u%04x", *p);
        else yEkle(y, (const char*)p, 1);
    }
    yEkle(y, "\"", 1);
}

// ─── Soket yardımcıları ──────────────────────────────────────────────────────
static int bekle(int fd, short olay, int ms) {
    struct pollfd p = { .fd = fd, .events = olay, .revents = 0 };
    int r;
    do { r = poll(&p, 1, ms); } while (r < 0 && errno == EINTR);
    return r > 0 && (p.revents & olay);
}

static int tamGonder(int fd, const void* veri, size_t n) {
    const char* p = (const char*)veri;
    while (n > 0) {
        if (!bekle(fd, POLLOUT, BEKLEME_MS)) return -1;
        ssize_t k = send(fd, p, n, MSG_NOSIGNAL);
        if (k < 0) { if (errno == EINTR || errno == EAGAIN) continue; return -1; }
        p += k; n -= (size_t)k;
    }
    return 0;
}

static ssize_t al(int fd, void* buf, size_t n) {
    if (!bekle(fd, POLLIN, BEKLEME_MS)) return -1;
    ssize_t k;
    do { k = recv(fd, buf, n, 0); } while (k < 0 && errno == EINTR);
    return k;
}

static const char* durumMetni(int kod) {
    switch (kod) {
        case 200: return "OK";
        case 201: return "Created";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 503: return "Service Unavailable";
        default:  return "Internal Server Error";
    }
}

// uz < 0: boyut bilinmiyor (akış); bağlantı kapanınca yanıt biter.
// ek kendi Cache-Control'ünü verirse varsayılan "no-store" eklenmez.
static int yanitBasligi(int fd, int kod, const char* tur, long long uz, const char* ek) {
    char b[1024], boy[48] = "";
    if (uz >= 0) snprintf(boy, sizeof(boy), "Content-Length: %lld\r\n", uz);
    const int onbellekVar = ek && strstr(ek, "Cache-Control:") != NULL;
    int n = snprintf(b, sizeof(b),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "%s"
        "Connection: close\r\n"
        "%s"
        "X-Content-Type-Options: nosniff\r\n"
        "Referrer-Policy: no-referrer\r\n"
        "%s"
        "\r\n",
        kod, durumMetni(kod), tur, boy, onbellekVar ? "" : "Cache-Control: no-store\r\n", ek ? ek : "");
    if (n <= 0 || n >= (int)sizeof(b)) return -1;
    return tamGonder(fd, b, (size_t)n);
}

static int yanit(int fd, int kod, const char* tur, const char* govde, size_t uz, const char* ek) {
    if (yanitBasligi(fd, kod, tur, (long long)uz, ek) < 0) return -1;
    return uz ? tamGonder(fd, govde, uz) : 0;
}

static int jsonYanit(int fd, int kod, Yazi* y) {
    if (y->hata) { free(y->b); return yanit(fd, 500, "application/json", "{\"hata\":\"liste cok buyuk\"}", 26, NULL); }
    int r = yanit(fd, kod, "application/json; charset=utf-8", y->b ? y->b : "{}", y->b ? y->n : 2, NULL);
    free(y->b);
    return r;
}

static int hata(int fd, int kod, const char* mesaj) {
    Yazi y = {0};
    yEkle(&y, "{\"hata\":", 8);
    yJson(&y, mesaj);
    yEkle(&y, "}", 1);
    return jsonYanit(fd, kod, &y);
}

// ─── URL ve yol işleme ───────────────────────────────────────────────────────
static int hexDeger(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// URL çözümü; %00 ve bozuk kodlamayı reddeder
static int urlCoz(const char* s, size_t uz, char* out, size_t maks) {
    size_t o = 0;
    for (size_t i = 0; i < uz; ++i) {
        char c = s[i];
        if (c == '+') c = ' ';
        else if (c == '%') {
            if (i + 2 >= uz) return 0;
            int a = hexDeger(s[i + 1]), b = hexDeger(s[i + 2]);
            if (a < 0 || b < 0) return 0;
            c = (char)(a * 16 + b);
            if (c == 0) return 0;
            i += 2;
        }
        if (o + 1 >= maks) return 0;
        out[o++] = c;
    }
    out[o] = '\0';
    return 1;
}

static int sorguDeger(const char* sorgu, const char* anahtar, char* out, size_t maks) {
    const size_t ka = strlen(anahtar);
    const char* p = sorgu;
    while (p && *p) {
        const char* son = strchr(p, '&');
        const size_t uz = son ? (size_t)(son - p) : strlen(p);
        if (uz > ka && !strncmp(p, anahtar, ka) && p[ka] == '=') return urlCoz(p + ka + 1, uz - ka - 1, out, maks);
        p = son ? son + 1 : NULL;
    }
    return 0;
}

// "/a/./b//c" → "/a/b/c". ".." veya kontrol karakteri varsa reddeder.
static int yolTemizle(const char* girdi, char* cikti, size_t maks) {
    if (girdi[0] != '/') return 0;
    size_t o = 0;
    const char* p = girdi;
    while (*p) {
        while (*p == '/') ++p;
        if (!*p) break;
        const char* bas = p;
        while (*p && *p != '/') {
            if ((unsigned char)*p < 0x20 || *p == '\\' || *p == ':') return 0;
            ++p;
        }
        const size_t uz = (size_t)(p - bas);
        if (uz == 1 && bas[0] == '.') continue;
        if (uz == 2 && bas[0] == '.' && bas[1] == '.') return 0;
        if (o + uz + 2 >= maks) return 0;
        cikti[o++] = '/';
        memcpy(cikti + o, bas, uz);
        o += uz;
    }
    if (o == 0) cikti[o++] = '/';
    cikti[o] = '\0';
    return 1;
}

static void tamYol(const char* yol, char* out, size_t maks) {
    snprintf(out, maks, "%s%s", KM_KOK, yol);
}

static int onEk(const char* yol, const char* on) {
    const size_t n = strlen(on);
    return !strncasecmp(yol, on, n) && (yol[n] == '\0' || yol[n] == '/');
}

enum { IZIN_YAZ, IZIN_SIL };

static int izinli(const char* yol, int islem) {
    if (!strcmp(yol, "/")) return 0;
    if (onEk(yol, "/Nintendo/Album")) return islem == IZIN_SIL && strcasecmp(yol, "/Nintendo/Album") != 0;
    if (onEk(yol, "/Nintendo") || onEk(yol, "/bootloader") || onEk(yol, "/emuMMC")) return 0;
    static const char* kritik[] = { "/payload.bin", "/boot.dat", "/boot.ini", "/hbmenu.nro" };
    for (size_t i = 0; i < sizeof(kritik) / sizeof(kritik[0]); ++i)
        if (!strcasecmp(yol, kritik[i])) return 0;
    if (onEk(yol, "/atmosphere")) {
        static const char* serbest[] = { "/atmosphere/contents", "/atmosphere/config", "/atmosphere/exefs_patches",
                                         "/atmosphere/kip_patches", "/atmosphere/hosts" };
        for (size_t i = 0; i < sizeof(serbest) / sizeof(serbest[0]); ++i)
            if (onEk(yol, serbest[i]) && strcasecmp(yol, serbest[i]) != 0) return 1;
        return 0;
    }
    return 1;
}

static const char* dosyaTuru(const char* ad, int* gosterilebilir) {
    const char* n = strrchr(ad, '.');
    *gosterilebilir = 0;
    if (!n) return "application/octet-stream";
    if (!strcasecmp(n, ".jpg") || !strcasecmp(n, ".jpeg")) { *gosterilebilir = 1; return "image/jpeg"; }
    if (!strcasecmp(n, ".png")) { *gosterilebilir = 1; return "image/png"; }
    if (!strcasecmp(n, ".mp4")) { *gosterilebilir = 1; return "video/mp4"; }
    if (!strcasecmp(n, ".txt") || !strcasecmp(n, ".ini") || !strcasecmp(n, ".log") ||
        !strcasecmp(n, ".json") || !strcasecmp(n, ".csv") || !strcasecmp(n, ".md")) {
        *gosterilebilir = 1;
        return "text/plain; charset=utf-8";
    }
    return "application/octet-stream";
}

// ─── Oturum ──────────────────────────────────────────────────────────────────
// Oturum anahtarı SD'de saklanır: modül yeniden başlasa da tarayıcı girişli kalır.
// PIN değişince (ya da "Yeni PIN oluştur") anahtar yenilenir ve eski oturumlar düşer.
static void tokenKaydet(void) {
    FILE* f = fopen(KMAG_OTURUM, "w");
    if (!f) return;
    fprintf(f, "pin=%s\ntoken=%s\n", g_tokenPin, g_token);
    fclose(f);
}

static void tokenYenile(void) {
    unsigned char r[TOKEN_UZ / 2];
    platformRastgele(r, sizeof(r));
    for (size_t i = 0; i < sizeof(r); ++i) snprintf(g_token + i * 2, 3, "%02x", r[i]);
    memcpy(g_tokenPin, g_ayar.pin, sizeof(g_tokenPin));
    tokenKaydet();
}

// Kayıtlı anahtar bu PIN'e aitse onu kullan; değilse yenisini üret
static void tokenHazirla(void) {
    FILE* f = fopen(KMAG_OTURUM, "r");
    char pin[16] = "", tok[TOKEN_UZ + 8] = "", satir[96];
    if (f) {
        while (fgets(satir, sizeof(satir), f)) {
            satir[strcspn(satir, "\r\n")] = '\0';
            if (!strncmp(satir, "pin=", 4)) snprintf(pin, sizeof(pin), "%.15s", satir + 4);
            else if (!strncmp(satir, "token=", 6)) snprintf(tok, sizeof(tok), "%.39s", satir + 6);
        }
        fclose(f);
    }
    int gecerli = strlen(tok) == TOKEN_UZ && strlen(g_ayar.pin) == 6 && !strcmp(pin, g_ayar.pin);
    for (int i = 0; gecerli && i < TOKEN_UZ; ++i) gecerli = isxdigit((unsigned char)tok[i]) != 0;
    if (!gecerli) { tokenYenile(); return; }
    memcpy(g_token, tok, TOKEN_UZ + 1);
    memcpy(g_tokenPin, g_ayar.pin, sizeof(g_tokenPin));
}

static int oturumVar(const Istek* r) {
    const char* p = r->cerez;
    while ((p = strstr(p, "km=")) != NULL) {
        if (p == r->cerez || p[-1] == ' ' || p[-1] == ';') {
            const char* t = p + 3;
            unsigned fark = 0;
            for (int i = 0; i < TOKEN_UZ; ++i) {
                if (!t[i]) return 0;
                fark |= (unsigned)(t[i] ^ g_token[i]);
            }
            const char s = t[TOKEN_UZ];
            return fark == 0 && (s == '\0' || s == ';' || s == ' ');
        }
        p += 3;
    }
    return 0;
}

// ─── İstek okuma ─────────────────────────────────────────────────────────────
static int istekOku(int fd, Istek* r) {
    memset(r, 0, sizeof(*r));
    r->uzunluk = -1;
    size_t n = 0;
    char* son = NULL;
    while (!son) {
        if (n >= BASLIK_MAKS) return 431;
        ssize_t k = al(fd, g_baslik + n, BASLIK_MAKS - n);
        if (k <= 0) return -1;
        n += (size_t)k;
        g_baslik[n] = '\0';
        son = strstr(g_baslik, "\r\n\r\n");
    }
    r->govdeBas = (size_t)(son - g_baslik) + 4;
    r->govdeUz = n - r->govdeBas;
    *son = '\0';

    // İstek satırı: YÖNTEM HEDEF HTTP/1.x
    char* satir = g_baslik;
    char* sp1 = strchr(satir, ' ');
    if (!sp1 || sp1 - satir >= (long)sizeof(r->yontem)) return 400;
    memcpy(r->yontem, satir, (size_t)(sp1 - satir));
    char* hedef = sp1 + 1;
    char* sp2 = strchr(hedef, ' ');
    if (!sp2 || hedef[0] != '/') return 400;
    *sp2 = '\0';
    char* soru = strchr(hedef, '?');
    if (soru) {
        *soru = '\0';
        if (strlen(soru + 1) >= sizeof(r->sorgu)) return 431;
        strcpy(r->sorgu, soru + 1);
    }
    if (strlen(hedef) >= sizeof(r->rota)) return 404;
    strcpy(r->rota, hedef);

    // Başlıklar
    char* p = strstr(sp2 + 1, "\r\n");
    while (p) {
        p += 2;
        char* sonraki = strstr(p, "\r\n");
        if (sonraki) *sonraki = '\0';
        if (!strncasecmp(p, "Content-Length:", 15)) r->uzunluk = atoll(p + 15);
        else if (!strncasecmp(p, "Cookie:", 7)) {
            const char* v = p + 7;
            while (*v == ' ') ++v;
            snprintf(r->cerez, sizeof(r->cerez), "%s", v);
        }
        p = sonraki;
    }
    return 0;
}

// Küçük gövdeleri (giriş formu) tampona okur
static int kucukGovde(int fd, const Istek* r, char* out, size_t maks) {
    if (r->uzunluk < 0 || (size_t)r->uzunluk >= maks) return 0;
    size_t var = r->govdeUz < (size_t)r->uzunluk ? r->govdeUz : (size_t)r->uzunluk;
    memcpy(out, g_baslik + r->govdeBas, var);
    while (var < (size_t)r->uzunluk) {
        ssize_t k = al(fd, out + var, (size_t)r->uzunluk - var);
        if (k <= 0) return 0;
        var += (size_t)k;
    }
    out[var] = '\0';
    return 1;
}

// ─── Rotalar ─────────────────────────────────────────────────────────────────
static int rGiris(int fd, const Istek* r) {
    const uint64_t simdi = platformMs();
    if (simdi < g_kilitBitis) return hata(fd, 429, "Çok fazla yanlış deneme. 1 dakika bekle.");
    char govde[64], pin[16];
    if (!kucukGovde(fd, r, govde, sizeof(govde)) || !sorguDeger(govde, "pin", pin, sizeof(pin)))
        return hata(fd, 400, "PIN eksik");

    unsigned fark = strlen(pin) != 6 || strlen(g_ayar.pin) != 6;
    for (int i = 0; i < 6 && pin[i] && g_ayar.pin[i]; ++i) fark |= (unsigned)(pin[i] ^ g_ayar.pin[i]);
    if (fark) {
        if (++g_yanlis >= 5) { g_yanlis = 0; g_kilitBitis = simdi + 60000; }
        return hata(fd, 401, "PIN yanlış");
    }
    g_yanlis = 0;
    char ek[160];
    snprintf(ek, sizeof(ek), "Set-Cookie: km=%s; Path=/; Max-Age=%d; HttpOnly; SameSite=Strict\r\n", g_token, OTURUM_SURE_SN);
    return yanit(fd, 200, "application/json", "{\"tamam\":true}", 14, ek);
}

static int rCikis(int fd) {
    tokenYenile(); // çıkış: hatırlanan bütün cihazlardaki oturumlar düşer
    return yanit(fd, 200, "application/json", "{\"tamam\":true}", 14,
                 "Set-Cookie: km=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict\r\n");
}

static void sayiVeyaNull(Yazi* y, const char* ad, int ok, double v, int ondalik) {
    if (ok) yYaz(y, "\"%s\":%.*f,", ad, ondalik, v);
    else yYaz(y, "\"%s\":null,", ad);
}

static int rDurum(int fd) {
    KmDurum d;
    memset(&d, 0, sizeof(d));
    platformDurum(&d);
    Yazi y = {0};
    yEkle(&y, "{", 1);
    sayiVeyaNull(&y, "pil", d.pilOk, d.pil, 0);
    yYaz(&y, "\"sarj\":%s,", d.sarj ? "true" : "false");
    sayiVeyaNull(&y, "soc", d.socOk, d.soc, 1);
    sayiVeyaNull(&y, "pcb", d.pcbOk, d.pcb, 1);
    sayiVeyaNull(&y, "fan", d.fanOk, d.fan, 0);
    sayiVeyaNull(&y, "cpu", d.saatOk, d.cpu, 0);
    sayiVeyaNull(&y, "gpu", d.saatOk, d.gpu, 0);
    sayiVeyaNull(&y, "mem", d.saatOk, d.mem, 0);
    sayiVeyaNull(&y, "ram", d.saatOk, d.ram / 10.0, 0);
    sayiVeyaNull(&y, "guc", d.saatOk, d.guc, 1);
    int kalan, dolum;
    kalanSureler(&d, &kalan, &dolum);
    if (kalan >= 0) yYaz(&y, "\"kalan_dk\":%d,", kalan); else yYaz(&y, "\"kalan_dk\":null,");
    if (dolum >= 0) yYaz(&y, "\"dolum_dk\":%d,", dolum); else yYaz(&y, "\"dolum_dk\":null,");
    if (d.pilSaglik > 0) yYaz(&y, "\"saglik\":%d,", d.pilSaglik);
    yYaz(&y, "\"sarj_sinir\":%d,\"sarj_durdu\":%s,", g_ayar.sarjSinir, g_sarjDurdu ? "true" : "false");
    yYaz(&y, "\"tid\":\"%016llX\",\"oyun\":", (unsigned long long)d.tid);
    yJson(&y, d.oyun);
    yYaz(&y, ",\"otokapat\":%d}", g_ayar.otokapat);
    return jsonYanit(fd, 200, &y);
}

typedef struct { char ad[256]; int klasor; long long boyut; long long zaman; } Oge;

static int ogeSirala(const void* a, const void* b) {
    const Oge* x = a; const Oge* z = b;
    if (x->klasor != z->klasor) return z->klasor - x->klasor;
    return strcasecmp(x->ad, z->ad);
}

static int rListe(int fd, const Istek* r) {
    char ham[YOL_MAKS], yol[YOL_MAKS], tam[YOL_MAKS + 16];
    if (!sorguDeger(r->sorgu, "yol", ham, sizeof(ham))) strcpy(ham, "/");
    if (!yolTemizle(ham, yol, sizeof(yol))) return hata(fd, 400, "Geçersiz yol");
    tamYol(yol, tam, sizeof(tam));
    DIR* d = opendir(tam);
    if (!d) return hata(fd, 404, "Klasör bulunamadı");

    size_t adet = 0, kap = 64;
    Oge* ogeler = malloc(kap * sizeof(Oge));
    if (!ogeler) { closedir(d); return hata(fd, 500, "Bellek yetersiz"); }
    struct dirent* e;
    while ((e = readdir(d)) != NULL && adet < 5000) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (adet == kap) {
            Oge* t = realloc(ogeler, kap * 2 * sizeof(Oge));
            if (!t) break;
            ogeler = t; kap *= 2;
        }
        Oge* o = &ogeler[adet];
        snprintf(o->ad, sizeof(o->ad), "%s", e->d_name);
        char cocuk[YOL_MAKS + 300];
        snprintf(cocuk, sizeof(cocuk), "%s%s%s", tam, tam[strlen(tam) - 1] == '/' ? "" : "/", e->d_name);
        struct stat st;
        if (stat(cocuk, &st) == 0) {
            o->klasor = S_ISDIR(st.st_mode);
            o->boyut = o->klasor ? 0 : (long long)st.st_size;
            o->zaman = (long long)st.st_mtime;
        } else {
            o->klasor = e->d_type == DT_DIR;
            o->boyut = 0;
            o->zaman = 0;
        }
        ++adet;
    }
    closedir(d);
    qsort(ogeler, adet, sizeof(Oge), ogeSirala);

    Yazi y = {0};
    yEkle(&y, "{\"yol\":", 7);
    yJson(&y, yol);
    // Bu klasörün içine yazılabilir mi? İçinde örnek bir yol üzerinden bak
    char ornek[YOL_MAKS + 4];
    snprintf(ornek, sizeof(ornek), "%s/_", strcmp(yol, "/") ? yol : "");
    yYaz(&y, ",\"yazilabilir\":%s,\"ogeler\":[", izinli(ornek, IZIN_YAZ) ? "true" : "false");
    for (size_t i = 0; i < adet; ++i) {
        if (i) yEkle(&y, ",", 1);
        yEkle(&y, "{\"ad\":", 6);
        yJson(&y, ogeler[i].ad);
        yYaz(&y, ",\"klasor\":%s,\"boyut\":%lld,\"zaman\":%lld}", ogeler[i].klasor ? "true" : "false", ogeler[i].boyut, ogeler[i].zaman);
    }
    yEkle(&y, "]}", 2);
    free(ogeler);
    return jsonYanit(fd, 200, &y);
}

typedef struct { char yol[160]; long long boyut; } AlbumOge;
typedef struct { AlbumOge* v; size_t n, kap; } AlbumListe;

static const char* tabanAd(const char* yol) {
    const char* s = strrchr(yol, '/');
    return s ? s + 1 : yol;
}

static int albumSirala(const void* a, const void* b) {
    // Dosya adları zaman damgasıyla başlar: büyük = yeni
    return strcmp(tabanAd(((const AlbumOge*)b)->yol), tabanAd(((const AlbumOge*)a)->yol));
}

static void albumTara(const char* goreli, AlbumListe* l, int derinlik) {
    if (derinlik > 5 || l->n >= ALBUM_MAKS) return;
    char tam[YOL_MAKS];
    tamYol(goreli, tam, sizeof(tam));
    DIR* d = opendir(tam);
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) != NULL && l->n < ALBUM_MAKS) {
        if (e->d_name[0] == '.') continue;
        char cocuk[YOL_MAKS];
        snprintf(cocuk, sizeof(cocuk), "%s/%s", goreli, e->d_name);
        char cocukTam[YOL_MAKS + 16];
        tamYol(cocuk, cocukTam, sizeof(cocukTam));
        struct stat st;
        if (stat(cocukTam, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { albumTara(cocuk, l, derinlik + 1); continue; }
        const char* uz = strrchr(e->d_name, '.');
        if (!uz || (strcasecmp(uz, ".jpg") && strcasecmp(uz, ".mp4"))) continue;
        if (strlen(cocuk) >= sizeof(l->v[0].yol)) continue;
        if (l->n == l->kap) {
            size_t yeni = l->kap ? l->kap * 2 : 128;
            AlbumOge* t = realloc(l->v, yeni * sizeof(AlbumOge));
            if (!t) break;
            l->v = t; l->kap = yeni;
        }
        strcpy(l->v[l->n].yol, cocuk);
        l->v[l->n].boyut = (long long)st.st_size;
        ++l->n;
    }
    closedir(d);
}

static int rAlbum(int fd, const Istek* r) {
    char t[16];
    long bas = sorguDeger(r->sorgu, "bas", t, sizeof(t)) ? atol(t) : 0;
    long adet = sorguDeger(r->sorgu, "adet", t, sizeof(t)) ? atol(t) : 60;
    if (bas < 0) bas = 0;
    if (adet < 1 || adet > 200) adet = 60;

    AlbumListe l = {0};
    albumTara("/Nintendo/Album", &l, 0);
    if (l.n) qsort(l.v, l.n, sizeof(AlbumOge), albumSirala);

    Yazi y = {0};
    yYaz(&y, "{\"toplam\":%zu,\"ogeler\":[", l.n);
    for (size_t i = (size_t)bas, k = 0; i < l.n && k < (size_t)adet; ++i, ++k) {
        if (k) yEkle(&y, ",", 1);
        yEkle(&y, "{\"yol\":", 7);
        yJson(&y, l.v[i].yol);
        const char* uz = strrchr(l.v[i].yol, '.');
        yYaz(&y, ",\"boyut\":%lld,\"video\":%s}", l.v[i].boyut, (uz && !strcasecmp(uz, ".mp4")) ? "true" : "false");
    }
    yEkle(&y, "]}", 2);
    free(l.v);
    return jsonYanit(fd, 200, &y);
}

static void dosyaAdiBasligi(const char* ad, char* out, size_t maks) {
    // RFC 5987: filename*=UTF-8''yuzde-kodlu
    size_t o = (size_t)snprintf(out, maks, "Content-Disposition: attachment; filename*=UTF-8''");
    for (const unsigned char* p = (const unsigned char*)ad; *p && o + 4 < maks; ++p) {
        if (isalnum(*p) || strchr("-._~", *p)) out[o++] = (char)*p;
        else o += (size_t)snprintf(out + o, maks - o, "%%%02X", *p);
    }
    snprintf(out + o, maks - o, "\r\n");
}

static int rIndir(int fd, const Istek* r) {
    char ham[YOL_MAKS], yol[YOL_MAKS], tam[YOL_MAKS + 16], t[4];
    if (!sorguDeger(r->sorgu, "yol", ham, sizeof(ham)) || !yolTemizle(ham, yol, sizeof(yol)))
        return hata(fd, 400, "Geçersiz yol");
    tamYol(yol, tam, sizeof(tam));
    struct stat st;
    if (stat(tam, &st) != 0 || !S_ISREG(st.st_mode)) return hata(fd, 404, "Dosya bulunamadı");
    FILE* f = fopen(tam, "rb");
    if (!f) return hata(fd, 404, "Dosya açılamadı");

    int goster = 0;
    const char* tur = dosyaTuru(yol, &goster);
    char ek[YOL_MAKS * 3 + 96];
    ek[0] = '\0';
    if (!(goster && sorguDeger(r->sorgu, "goster", t, sizeof(t)) && t[0] == '1'))
        dosyaAdiBasligi(tabanAd(yol), ek, sizeof(ek));

    int sonuc = yanitBasligi(fd, 200, tur, (long long)st.st_size, ek);
    size_t n;
    while (sonuc == 0 && (n = fread(g_tampon, 1, sizeof(g_tampon), f)) > 0) sonuc = tamGonder(fd, g_tampon, n);
    fclose(f);
    return sonuc;
}

static int rYukle(int fd, const Istek* r) {
    char ham[YOL_MAKS], yol[YOL_MAKS], tam[YOL_MAKS + 16], gecici[YOL_MAKS + 48], t[4];
    if (!sorguDeger(r->sorgu, "yol", ham, sizeof(ham)) || !yolTemizle(ham, yol, sizeof(yol)) || !strcmp(yol, "/"))
        return hata(fd, 400, "Geçersiz yol");
    if (!izinli(yol, IZIN_YAZ)) return hata(fd, 403, "Bu klasör korumalı, buraya yazılamaz");
    if (r->uzunluk < 0) return hata(fd, 400, "Boyut bilinmiyor");
    if (r->uzunluk > DOSYA_MAKS) return hata(fd, 413, "Dosya 4 GB'tan büyük olamaz");

    tamYol(yol, tam, sizeof(tam));
    const int uzerine = sorguDeger(r->sorgu, "uzerine", t, sizeof(t)) && t[0] == '1';
    struct stat st;
    if (stat(tam, &st) == 0) {
        if (S_ISDIR(st.st_mode)) return hata(fd, 409, "Aynı adda klasör var");
        if (!uzerine) return hata(fd, 409, "Dosya zaten var");
    }
    snprintf(gecici, sizeof(gecici), "%s.km-yukleniyor", tam);
    FILE* f = fopen(gecici, "wb");
    if (!f) return hata(fd, 404, "Hedef klasör yok ya da yazılamıyor");

    long long kalan = r->uzunluk;
    int ok = 1;
    size_t ilk = r->govdeUz < (size_t)kalan ? r->govdeUz : (size_t)kalan;
    if (ilk && fwrite(g_baslik + r->govdeBas, 1, ilk, f) != ilk) ok = 0;
    kalan -= (long long)ilk;
    while (ok && kalan > 0) {
        ssize_t k = al(fd, g_tampon, kalan < (long long)sizeof(g_tampon) ? (size_t)kalan : sizeof(g_tampon));
        if (k <= 0) { ok = 0; break; }
        if (fwrite(g_tampon, 1, (size_t)k, f) != (size_t)k) { ok = 0; break; }
        kalan -= k;
    }
    if (fclose(f) != 0) ok = 0;
    if (!ok) {
        remove(gecici);
        return hata(fd, 500, "Yükleme yarıda kaldı ya da SD dolu");
    }
    // Düzenleyici "yedek=1" gönderir: eski hali .bak olarak kalır
    if (uzerine && sorguDeger(r->sorgu, "yedek", t, sizeof(t)) && t[0] == '1' && stat(tam, &st) == 0) {
        char bak[YOL_MAKS + 24];
        snprintf(bak, sizeof(bak), "%s.bak", tam);
        remove(bak);
        rename(tam, bak);
    }
    if (uzerine) remove(tam);
    if (rename(gecici, tam) != 0) {
        remove(gecici);
        return hata(fd, 500, "Dosya yerine konamadı");
    }
    return yanit(fd, 201, "application/json", "{\"tamam\":true}", 14, NULL);
}

static int rKlasor(int fd, const Istek* r) {
    char ham[YOL_MAKS], yol[YOL_MAKS], tam[YOL_MAKS + 16];
    if (!sorguDeger(r->sorgu, "yol", ham, sizeof(ham)) || !yolTemizle(ham, yol, sizeof(yol)))
        return hata(fd, 400, "Geçersiz yol");
    if (!izinli(yol, IZIN_YAZ)) return hata(fd, 403, "Bu klasör korumalı");
    tamYol(yol, tam, sizeof(tam));
    if (mkdir(tam, 0777) != 0) return hata(fd, 409, errno == EEXIST ? "Zaten var" : "Oluşturulamadı");
    return yanit(fd, 201, "application/json", "{\"tamam\":true}", 14, NULL);
}

static int rSil(int fd, const Istek* r) {
    char ham[YOL_MAKS], yol[YOL_MAKS], tam[YOL_MAKS + 16];
    if (!sorguDeger(r->sorgu, "yol", ham, sizeof(ham)) || !yolTemizle(ham, yol, sizeof(yol)))
        return hata(fd, 400, "Geçersiz yol");
    if (!izinli(yol, IZIN_SIL)) return hata(fd, 403, "Bu konum korumalı, silinemez");
    tamYol(yol, tam, sizeof(tam));
    struct stat st;
    if (stat(tam, &st) != 0) return hata(fd, 404, "Bulunamadı");
    // Klasörler sadece boşsa silinir: yanlışlıkla toplu silme olmasın
    const int sonuc = S_ISDIR(st.st_mode) ? rmdir(tam) : remove(tam);
    if (sonuc != 0) return hata(fd, 409, S_ISDIR(st.st_mode) ? "Klasör boş değil" : "Silinemedi");
    return yanit(fd, 200, "application/json", "{\"tamam\":true}", 14, NULL);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Oyunlar, kayıt yedekleme, pil, sistem, ekran, modlar
// ═════════════════════════════════════════════════════════════════════════════
#define OYUN_ADLARI   KMAG_DIZIN "/oyun-adlari.txt"
#define IKON_DIZIN    KMAG_DIZIN "/ikon"
#define MOD_DIZIN     KM_KOK "/atmosphere/contents"
#define KAPALI_MOD    KM_KOK "/atmosphere/kapali_modlar"
#define OYUN_MAKS     400
#define KAYIT_MAKS    400
#define AD_MAKS       256
#define LITE_PIL_WH   13.6   // Switch Lite: 3570 mAh × ~3.8 V

// ─── Oyun adları (SD'de önbellek: ns her seferinde sorulmasın) ──────────────
typedef struct { uint64_t tid; char ad[96]; } AdKaydi;
static AdKaydi g_adlar[AD_MAKS];
static int     g_adN = -1;

static void adlariYukle(void) {
    g_adN = 0;
    FILE* f = fopen(OYUN_ADLARI, "r");
    if (!f) return;
    char satir[160];
    while (g_adN < AD_MAKS && fgets(satir, sizeof(satir), f)) {
        satir[strcspn(satir, "\r\n")] = '\0';
        char* eq = strchr(satir, '=');
        if (!eq || eq - satir != 16) continue;
        *eq = '\0';
        g_adlar[g_adN].tid = strtoull(satir, NULL, 16);
        snprintf(g_adlar[g_adN].ad, sizeof(g_adlar[0].ad), "%s", eq + 1);
        if (g_adlar[g_adN].tid && g_adlar[g_adN].ad[0]) ++g_adN;
    }
    fclose(f);
}

static const char* oyunAdiBul(uint64_t tid) {
    if (g_adN < 0) adlariYukle();
    for (int i = 0; i < g_adN; ++i) if (g_adlar[i].tid == tid) return g_adlar[i].ad;
    char ad[96];
    if (!platformOyunAdi(tid, ad, sizeof(ad)) || !ad[0]) return NULL;
    for (char* p = ad; *p; ++p) if (*p == '\n' || *p == '\r' || *p == '=') *p = ' ';
    mkdir(KMAG_DIZIN, 0777);
    FILE* f = fopen(OYUN_ADLARI, "a");
    if (f) { fprintf(f, "%016llX=%s\n", (unsigned long long)tid, ad); fclose(f); }
    if (g_adN < AD_MAKS) {
        g_adlar[g_adN].tid = tid;
        snprintf(g_adlar[g_adN].ad, sizeof(g_adlar[0].ad), "%s", ad);
        return g_adlar[g_adN++].ad;
    }
    static char son[96];
    snprintf(son, sizeof(son), "%s", ad);
    return son;
}

static int tidOku(const Istek* r, const char* anahtar, uint64_t* tid) {
    char t[24];
    if (!sorguDeger(r->sorgu, anahtar, t, sizeof(t)) || strlen(t) != 16) return 0;
    for (int i = 0; i < 16; ++i) if (!isxdigit((unsigned char)t[i])) return 0;
    *tid = strtoull(t, NULL, 16);
    return *tid != 0;
}

// ─── /api/oyunlar ────────────────────────────────────────────────────────────
static int oyunSirala(const void* a, const void* b) {
    const KmOyun* x = a; const KmOyun* y = b;
    if (x->son != y->son) return x->son < y->son ? 1 : -1;   // en son oynanan üstte
    return x->dakika < y->dakika ? 1 : (x->dakika > y->dakika ? -1 : 0);
}

static int rOyunlar(int fd) {
    KmOyun* v = malloc(OYUN_MAKS * sizeof(KmOyun));
    if (!v) return hata(fd, 500, "Bellek yetersiz");
    const int n = platformOyunlar(v, OYUN_MAKS);
    if (n > 1) qsort(v, (size_t)n, sizeof(KmOyun), oyunSirala);
    Yazi y = {0};
    yEkle(&y, "{\"oyunlar\":[", 12);
    for (int i = 0; i < n; ++i) {
        const char* ad = oyunAdiBul(v[i].tid);
        if (i) yEkle(&y, ",", 1);
        yYaz(&y, "{\"tid\":\"%016llX\",\"ad\":", (unsigned long long)v[i].tid);
        yJson(&y, ad ? ad : "");
        yYaz(&y, ",\"dakika\":%llu,\"acilis\":%u,\"ilk\":%lld,\"son\":%lld}",
             (unsigned long long)v[i].dakika, v[i].acilis, (long long)v[i].ilk, (long long)v[i].son);
    }
    yEkle(&y, "]}", 2);
    free(v);
    return jsonYanit(fd, 200, &y);
}

// ─── /api/ikon?tid= ──────────────────────────────────────────────────────────
static int rIkon(int fd, const Istek* r) {
    uint64_t tid;
    if (!tidOku(r, "tid", &tid)) return hata(fd, 400, "tid eksik");
    char yol[160];
    snprintf(yol, sizeof(yol), "%s/%016llX.jpg", IKON_DIZIN, (unsigned long long)tid);
    static const char* onbellek = "Cache-Control: private, max-age=604800\r\n";
    FILE* f = fopen(yol, "rb");
    if (!f) {
        unsigned char* jpeg = NULL;
        size_t boyut = 0;
        if (!platformOyunIkon(tid, &jpeg, &boyut) || !jpeg || !boyut) { free(jpeg); return hata(fd, 404, "İkon yok"); }
        mkdir(KMAG_DIZIN, 0777);
        mkdir(IKON_DIZIN, 0777);
        FILE* w = fopen(yol, "wb");
        if (w) { fwrite(jpeg, 1, boyut, w); fclose(w); }
        const int sonuc = yanit(fd, 200, "image/jpeg", (const char*)jpeg, boyut, onbellek);
        free(jpeg);
        return sonuc;
    }
    fseek(f, 0, SEEK_END);
    const long boyut = ftell(f);
    fseek(f, 0, SEEK_SET);
    int sonuc = yanitBasligi(fd, 200, "image/jpeg", boyut, onbellek);
    size_t n;
    while (sonuc == 0 && (n = fread(g_tampon, 1, sizeof(g_tampon), f)) > 0) sonuc = tamGonder(fd, g_tampon, n);
    fclose(f);
    return sonuc;
}

// ─── /api/kayitlar ───────────────────────────────────────────────────────────
static int rKayitlar(int fd) {
    KmKayit* v = malloc(KAYIT_MAKS * sizeof(KmKayit));
    if (!v) return hata(fd, 500, "Bellek yetersiz");
    const int n = platformKayitlar(v, KAYIT_MAKS);
    Yazi y = {0};
    yEkle(&y, "{\"kayitlar\":[", 13);
    for (int i = 0; i < n; ++i) {
        if (i) yEkle(&y, ",", 1);
        yYaz(&y, "{\"tid\":\"%016llX\",\"uid\":\"%016llX%016llX\",\"kullanici\":", (unsigned long long)v[i].tid,
             (unsigned long long)v[i].uid[0], (unsigned long long)v[i].uid[1]);
        yJson(&y, v[i].kullanici);
        yYaz(&y, ",\"boyut\":%lld}", (long long)v[i].boyut);
    }
    yEkle(&y, "]}", 2);
    free(v);
    return jsonYanit(fd, 200, &y);
}

// ─── Zip (sıkıştırmasız) ─────────────────────────────────────────────────────
// İki geçiş: önce bütün dosyaların boyutu ve CRC'si hesaplanır, sonra zip tek
// parça halinde gönderilir. Böylece her zip programı açar ve tarayıcı indirme
// ilerlemesini gösterir. Kayıtlar küçük: zip64 gerekmez (4 GB sınırı).
static uint32_t g_crcTablo[256];

static void crcHazirla(void) {
    if (g_crcTablo[1]) return;
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        g_crcTablo[i] = c;
    }
}

static uint32_t crcEkle(uint32_t crc, const unsigned char* p, size_t n) {
    crc = ~crc;
    while (n--) crc = g_crcTablo[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

typedef struct { char* ad; uint32_t crc, boyut, konum; int klasor; } ZipOge;
typedef struct {
    int fd; int hata;
    const char* kok;
    uint64_t toplam;
    uint32_t konum;
    uint16_t saat, tarih;
    ZipOge* v; size_t n, kap;
} Zip;

static void le16(unsigned char* p, uint16_t v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); }
static void le32(unsigned char* p, uint32_t v) { le16(p, (uint16_t)v); le16(p + 2, (uint16_t)(v >> 16)); }

static void zipYaz(Zip* z, const void* veri, size_t n) {
    if (z->hata) return;
    if (tamGonder(z->fd, veri, n) < 0) { z->hata = 1; return; }
    z->konum += (uint32_t)n;
}

static ZipOge* zipOgeEkle(Zip* z, const char* ad, int klasor) {
    if (z->n >= 60000) { z->hata = 1; return NULL; }
    if (z->n == z->kap) {
        size_t yeni = z->kap ? z->kap * 2 : 64;
        ZipOge* t = realloc(z->v, yeni * sizeof(ZipOge));
        if (!t) { z->hata = 1; return NULL; }
        z->v = t; z->kap = yeni;
    }
    ZipOge* o = &z->v[z->n];
    o->ad = strdup(ad);
    if (!o->ad) { z->hata = 1; return NULL; }
    o->crc = 0; o->boyut = 0; o->konum = 0; o->klasor = klasor;
    ++z->n;
    return o;
}

// 1. geçiş: dosyaları gez, boyut ve CRC hesapla
static void zipTopla(Zip* z, const char* goreli, int derinlik) {
    if (derinlik > 16 || z->hata) return;
    char tam[YOL_MAKS * 2];
    snprintf(tam, sizeof(tam), "%s%s", z->kok, goreli);
    DIR* d = opendir(tam);
    if (!d) return;
    struct dirent* e;
    while (!z->hata && (e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char cocuk[YOL_MAKS];
        if ((size_t)snprintf(cocuk, sizeof(cocuk), "%s%s", goreli, e->d_name) >= sizeof(cocuk) - 2) continue;
        char cocukTam[YOL_MAKS * 2];
        snprintf(cocukTam, sizeof(cocukTam), "%s%s", z->kok, cocuk);
        struct stat st;
        const int klasor = stat(cocukTam, &st) == 0 ? S_ISDIR(st.st_mode) : (e->d_type == DT_DIR);
        if (klasor) {
            strcat(cocuk, "/");
            if (!zipOgeEkle(z, cocuk, 1)) break;
            z->toplam += 30 + 46 + 2 * strlen(cocuk);
            zipTopla(z, cocuk, derinlik + 1);
            continue;
        }
        FILE* f = fopen(cocukTam, "rb");
        if (!f) continue;
        ZipOge* o = zipOgeEkle(z, cocuk, 0);
        if (!o) { fclose(f); break; }
        size_t n;
        uint64_t boyut = 0;
        while ((n = fread(g_tampon, 1, sizeof(g_tampon), f)) > 0) {
            o->crc = crcEkle(o->crc, (const unsigned char*)g_tampon, n);
            boyut += n;
        }
        fclose(f);
        if (boyut > 0xF0000000ULL) { z->hata = 1; break; }
        o->boyut = (uint32_t)boyut;
        z->toplam += 30 + 46 + 2 * strlen(cocuk) + boyut;
    }
    closedir(d);
}

// 2. geçiş: yerel başlık + veri, sonra merkez dizin
static void zipGonder(Zip* z) {
    unsigned char b[46];
    for (size_t i = 0; i < z->n && !z->hata; ++i) {
        ZipOge* o = &z->v[i];
        o->konum = z->konum;
        const uint16_t adUz = (uint16_t)strlen(o->ad);
        le32(b, 0x04034b50); le16(b + 4, 20); le16(b + 6, 0x0800); // UTF-8 adlar
        le16(b + 8, 0); le16(b + 10, z->saat); le16(b + 12, z->tarih);
        le32(b + 14, o->crc); le32(b + 18, o->boyut); le32(b + 22, o->boyut);
        le16(b + 26, adUz); le16(b + 28, 0);
        zipYaz(z, b, 30);
        zipYaz(z, o->ad, adUz);
        if (o->klasor) continue;
        char tam[YOL_MAKS * 2];
        snprintf(tam, sizeof(tam), "%s%s", z->kok, o->ad);
        FILE* f = fopen(tam, "rb");
        uint32_t kalan = o->boyut;
        while (f && kalan > 0 && !z->hata) {
            const size_t n = fread(g_tampon, 1, kalan < sizeof(g_tampon) ? kalan : sizeof(g_tampon), f);
            if (n == 0) break;
            zipYaz(z, g_tampon, n);
            kalan -= (uint32_t)n;
        }
        if (f) fclose(f);
        if (kalan) z->hata = 1; // dosya iki geçiş arasında değişti: boyut tutmaz, bağlantıyı kes
    }
    const uint32_t mdBas = z->konum;
    for (size_t i = 0; i < z->n && !z->hata; ++i) {
        const ZipOge* o = &z->v[i];
        const uint16_t adUz = (uint16_t)strlen(o->ad);
        le32(b, 0x02014b50); le16(b + 4, 20); le16(b + 6, 20);
        le16(b + 8, 0x0800); le16(b + 10, 0);
        le16(b + 12, z->saat); le16(b + 14, z->tarih);
        le32(b + 16, o->crc); le32(b + 20, o->boyut); le32(b + 24, o->boyut);
        le16(b + 28, adUz); le16(b + 30, 0); le16(b + 32, 0); le16(b + 34, 0); le16(b + 36, 0);
        le32(b + 38, o->klasor ? 0x10 : 0); le32(b + 42, o->konum);
        zipYaz(z, b, 46);
        zipYaz(z, o->ad, adUz);
    }
    le32(b, 0x06054b50); le16(b + 4, 0); le16(b + 6, 0);
    le16(b + 8, (uint16_t)z->n); le16(b + 10, (uint16_t)z->n);
    le32(b + 12, z->konum - mdBas); le32(b + 16, mdBas); le16(b + 20, 0);
    zipYaz(z, b, 22);
}

static void zipTemizle(Zip* z) {
    for (size_t i = 0; i < z->n; ++i) free(z->v[i].ad);
    free(z->v);
    z->v = NULL; z->n = z->kap = 0;
}

static void dosyaAdinaUygun(const char* s, char* out, size_t maks) {
    size_t o = 0;
    for (const unsigned char* p = (const unsigned char*)s; *p && o + 1 < maks; ++p)
        out[o++] = (*p < 0x20 || strchr("/\\:*?\"<>|", *p)) ? '_' : (char)*p;
    out[o] = '\0';
}

// ─── /api/kayit?tid=&uid= : kaydı zip olarak indir (salt okunur) ────────────
static int rKayit(int fd, const Istek* r) {
    uint64_t tid, uid[2];
    char t[40];
    if (!tidOku(r, "tid", &tid)) return hata(fd, 400, "tid eksik");
    if (!sorguDeger(r->sorgu, "uid", t, sizeof(t)) || strlen(t) != 32) return hata(fd, 400, "uid eksik");
    for (int i = 0; i < 32; ++i) if (!isxdigit((unsigned char)t[i])) return hata(fd, 400, "uid geçersiz");
    char yarim[17];
    memcpy(yarim, t, 16); yarim[16] = '\0'; uid[0] = strtoull(yarim, NULL, 16);
    memcpy(yarim, t + 16, 16); uid[1] = strtoull(yarim, NULL, 16);

    // Kullanıcı adını dosya adı için bul
    char kullanici[40] = "";
    KmKayit* v = malloc(KAYIT_MAKS * sizeof(KmKayit));
    if (v) {
        const int n = platformKayitlar(v, KAYIT_MAKS);
        for (int i = 0; i < n; ++i)
            if (v[i].tid == tid && v[i].uid[0] == uid[0] && v[i].uid[1] == uid[1]) snprintf(kullanici, sizeof(kullanici), "%s", v[i].kullanici);
        free(v);
    }

    const char* kok = platformKayitAc(tid, uid);
    if (!kok) return hata(fd, 409, "Kayıt açılamadı. Oyun açıksa kapatıp tekrar dene.");

    const char* oyun = oyunAdiBul(tid);
    const time_t simdi = (time_t)platformZaman();
    struct tm zt;
    struct tm* lt = gmtime(&simdi);
    if (lt) zt = *lt; else memset(&zt, 0, sizeof(zt));
    char ham[200], ad[200];
    // Tarayıcı yerel saatle bir ad önerir (Switch saat dilimini bu modülden okumuyoruz)
    if (!sorguDeger(r->sorgu, "ad", ham, sizeof(ham) - 8) || !ham[0])
        snprintf(ham, sizeof(ham), "%s%s%s_%04d%02d%02d-%02d%02d", oyun ? oyun : "kayit",
                 kullanici[0] ? "_" : "", kullanici, zt.tm_year + 1900, zt.tm_mon + 1, zt.tm_mday, zt.tm_hour, zt.tm_min);
    if (strlen(ham) < 4 || strcasecmp(ham + strlen(ham) - 4, ".zip")) strcat(ham, ".zip");
    dosyaAdinaUygun(ham, ad, sizeof(ad));
    char ek[700];
    dosyaAdiBasligi(ad, ek, sizeof(ek));

    crcHazirla();
    Zip z;
    memset(&z, 0, sizeof(z));
    z.fd = fd;
    z.kok = kok;
    z.toplam = 22;
    z.saat = (uint16_t)((zt.tm_hour << 11) | (zt.tm_min << 5) | (zt.tm_sec / 2));
    z.tarih = (uint16_t)(((zt.tm_year + 1900 - 1980) << 9) | ((zt.tm_mon + 1) << 5) | zt.tm_mday);
    zipTopla(&z, "", 0);
    if (z.hata || z.toplam > 0xFFFFFFFFULL) {
        zipTemizle(&z);
        platformKayitKapat();
        return hata(fd, 500, "Kayıt okunamadı ya da çok büyük");
    }
    if (yanitBasligi(fd, 200, "application/zip", (long long)z.toplam, ek) == 0) zipGonder(&z);
    zipTemizle(&z);
    platformKayitKapat();
    return z.hata ? -1 : 0;
}

// ─── Pil geçmişi (2 dakikada bir örnek, son 24 saat, bellekte) ──────────────
#ifndef GECMIS_ARALIK_MS
#define GECMIS_ARALIK_MS 120000
#endif
#define GECMIS_MAKS      720
typedef struct { int64_t zaman; uint64_t tid; int16_t guc; int16_t soc; uint8_t pil, sarj; } PilOrnek;
static PilOrnek g_gecmis[GECMIS_MAKS];
static int g_gecmisBas = 0, g_gecmisN = 0;

static void gecmisEkle(void) {
    KmDurum d;
    memset(&d, 0, sizeof(d));
    platformDurum(&d);
    if (!d.pilOk) return;
    PilOrnek* o = &g_gecmis[(g_gecmisBas + g_gecmisN) % GECMIS_MAKS];
    o->zaman = platformZaman();
    o->tid = d.tid;
    o->pil = (uint8_t)d.pil;
    o->sarj = d.sarj ? 1 : 0;
    o->guc = d.saatOk ? (int16_t)(d.guc * 10.0f) : 0;
    o->soc = d.socOk ? (int16_t)(d.soc * 10.0f) : 0;
    if (g_gecmisN < GECMIS_MAKS) ++g_gecmisN; else g_gecmisBas = (g_gecmisBas + 1) % GECMIS_MAKS;
}

static int rGecmis(int fd) {
    Yazi y = {0};
    yEkle(&y, "{\"ornekler\":[", 13);
    for (int i = 0; i < g_gecmisN; ++i) {
        const PilOrnek* o = &g_gecmis[(g_gecmisBas + i) % GECMIS_MAKS];
        if (i) yEkle(&y, ",", 1);
        yYaz(&y, "[%lld,%u,%u,%.1f,%.1f,\"%016llX\"]", (long long)o->zaman, o->pil, o->sarj, o->guc / 10.0, o->soc / 10.0,
             (unsigned long long)o->tid);
    }
    yEkle(&y, "]}", 2);
    return jsonYanit(fd, 200, &y);
}

// ─── Şarj sınırı ─────────────────────────────────────────────────────────────
// Pil sınıra gelince şarjı durdurur (konsol prizden çalışmaya devam eder),
// 5 puan düşünce yeniden başlatır. Şarj aleti çıkınca, sınır kapanınca, pil
// %20'nin altına inince ya da modül kapanırken şarj her zaman geri açılır.
static int g_sarjIlk = 1;

static void sarjSiniriUygula(int kapaniyor) {
    int pil = 0, takili = 0, etkin = 1;
    if (!platformSarjDurumu(&pil, &takili, &etkin)) return;
    const int sinir = kapaniyor ? 0 : g_ayar.sarjSinir;
    if (!etkin) {
        // Kapalıyken: sınır yoksa, alet çıktıysa, pil azaldıysa ya da sınırın 5 altına indiyse aç.
        // İlk turda şarj kapalı bulunursa (önceki çalışmamızdan kalmış olabilir) bizim sayılır.
        const int bizim = g_sarjDurdu || g_sarjIlk;
        if (bizim && (sinir == 0 || !takili || pil < 20 || pil <= sinir - 5)) {
            if (platformSarjAyarla(1)) g_sarjDurdu = 0;
        } else if (bizim) {
            g_sarjDurdu = 1;
        }
    } else if (sinir > 0 && takili && pil >= sinir) {
        if (platformSarjAyarla(0)) g_sarjDurdu = 1;
    }
    g_sarjIlk = 0;
}

// Bekleyen bakım işleri: ana döngü her turda çağırır
static uint64_t g_sonSarj = 0, g_sonGecmis = 0;
static void bakim(uint64_t simdi) {
    if (g_sonSarj == 0 || simdi - g_sonSarj >= 5000) { g_sonSarj = simdi; sarjSiniriUygula(0); }
    if (g_sonGecmis == 0 || simdi - g_sonGecmis >= GECMIS_ARALIK_MS) { g_sonGecmis = simdi; gecmisEkle(); }
}

// Kalan süre (dk): pildeyken tüketimden, şarjdayken dolum hızından. -1 = hesaplanamıyor
static void kalanSureler(const KmDurum* d, int* kalan, int* dolum) {
    *kalan = *dolum = -1;
    if (!d->pilOk || !d->saatOk) return;
    double saglik = d->pilSaglik > 0 ? d->pilSaglik / 100.0 : 1.0;
    if (saglik < 0.5) saglik = 0.5;
    if (saglik > 1.0) saglik = 1.0;
    const double wh = LITE_PIL_WH * saglik;
    const double w = d->guc < 0 ? -d->guc : d->guc;
    if (w < 0.3) return;
    if (!d->sarj) {
        *kalan = (int)(wh * d->pil / 100.0 / w * 60.0);
    } else if (d->guc > 0) {
        const int hedef = g_ayar.sarjSinir > 0 ? g_ayar.sarjSinir : 100;
        if (d->pil >= hedef) { *dolum = 0; return; }
        // Son %20'de şarj yavaşlar (sabit voltaj evresi): kaba bir pay
        const double yavas = hedef > 80 ? (hedef - (d->pil > 80 ? d->pil : 80)) * 0.6 : 0;
        *dolum = (int)((wh * (hedef - d->pil) / 100.0 / w * 60.0) + yavas);
        if (*dolum < 1) *dolum = 1; // hedefin altındayken "doldu" deme
    }
}

// ─── /api/sistem: sürümler, SD, Nintendo kalkanı, şarj sınırı ───────────────
static int rSistem(int fd) {
    KmSistem s;
    memset(&s, 0, sizeof(s));
    s.emummc = -1;
    platformSistem(&s);
    KmKalkan k;
    memset(&k, 0, sizeof(k));
    k.emummc = s.emummc == 1;
    k.internet = s.internet;
    kalkanDegerlendir(&k);
    int pil = 0, takili = 0, etkin = 1;
    const int sarjOk = platformSarjDurumu(&pil, &takili, &etkin);

    Yazi y = {0};
    yEkle(&y, "{\"ams\":", 7); yJson(&y, s.ams);
    yEkle(&y, ",\"fw\":", 6); yJson(&y, s.fw);
    yYaz(&y, ",\"emummc\":%d,\"internet\":%s,\"sdBos\":%lld,\"sdToplam\":%lld", s.emummc, s.internet ? "true" : "false",
         (long long)s.sdBos, (long long)s.sdToplam);
    yYaz(&y, ",\"kalkan\":{\"seviye\":%d,\"ozet\":", k.seviye); yJson(&y, k.ozet);
    yEkle(&y, ",\"hosts\":", 9); yJson(&y, k.hostsDosya);
    yYaz(&y, ",\"engel\":%d,\"joker\":%s,\"dnsKapali\":%s}", k.engelSayisi, k.joker ? "true" : "false", k.dnsKapali ? "true" : "false");
    yYaz(&y, ",\"sarjSinir\":%d,\"sarjDurdu\":%s,\"takili\":%s}", g_ayar.sarjSinir,
         (sarjOk && !etkin) ? "true" : "false", (sarjOk && takili) ? "true" : "false");
    return jsonYanit(fd, 200, &y);
}

// ─── /api/ekran: anlık ekran görüntüsü ───────────────────────────────────────
static int rEkran(int fd) {
    unsigned char* jpeg = NULL;
    size_t boyut = 0;
    if (!platformEkran(&jpeg, &boyut) || !jpeg) {
        free(jpeg);
        return hata(fd, 503, "Ekran görüntüsü alınamadı");
    }
    const int sonuc = yanit(fd, 200, "image/jpeg", (const char*)jpeg, boyut, NULL);
    free(jpeg);
    return sonuc;
}

// ─── Mod yöneticisi ──────────────────────────────────────────────────────────
// atmosphere/contents/<TID> (açık) ↔ atmosphere/kapali_modlar/<TID> (kapalı).
// Sadece oyun kimlikleri (0100…): sistem modüllerine dokunulmaz.
static int oyunTidAdi(const char* ad, uint64_t* tid) {
    if (strlen(ad) != 16) return 0;
    for (int i = 0; i < 16; ++i) if (!isxdigit((unsigned char)ad[i])) return 0;
    *tid = strtoull(ad, NULL, 16);
    return (*tid >> 56) == 0x01 && *tid >= 0x0100000000010000ULL;
}

static void modlariYaz(Yazi* y, const char* dizin, int acik, int* ilk) {
    DIR* d = opendir(dizin);
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
        uint64_t tid;
        if (!oyunTidAdi(e->d_name, &tid)) continue;
        char yol[YOL_MAKS];
        snprintf(yol, sizeof(yol), "%s/%s", dizin, e->d_name);
        DIR* alt = opendir(yol);
        if (!alt) continue;
        if (!*ilk) yEkle(y, ",", 1);
        *ilk = 0;
        const char* ad = oyunAdiBul(tid);
        yYaz(y, "{\"tid\":\"%016llX\",\"acik\":%s,\"ad\":", (unsigned long long)tid, acik ? "true" : "false");
        yJson(y, ad ? ad : "");
        yEkle(y, ",\"icerik\":[", 11);
        struct dirent* a;
        int k = 0;
        while ((a = readdir(alt)) != NULL) {
            if (a->d_name[0] == '.') continue;
            if (k++) yEkle(y, ",", 1);
            yJson(y, a->d_name);
        }
        closedir(alt);
        yEkle(y, "]}", 2);
    }
    closedir(d);
}

static int rModlar(int fd) {
    Yazi y = {0};
    int ilk = 1;
    yEkle(&y, "{\"modlar\":[", 11);
    modlariYaz(&y, MOD_DIZIN, 1, &ilk);
    modlariYaz(&y, KAPALI_MOD, 0, &ilk);
    yEkle(&y, "]}", 2);
    return jsonYanit(fd, 200, &y);
}

static int rMod(int fd, const Istek* r) {
    uint64_t tid;
    char t[4];
    if (!tidOku(r, "tid", &tid) || (tid >> 56) != 0x01 || tid < 0x0100000000010000ULL) return hata(fd, 400, "Geçersiz oyun");
    if (!sorguDeger(r->sorgu, "ac", t, sizeof(t))) return hata(fd, 400, "ac eksik");
    const int ac = t[0] == '1';
    char acikYol[160], kapaliYol[160];
    snprintf(acikYol, sizeof(acikYol), "%s/%016llX", MOD_DIZIN, (unsigned long long)tid);
    snprintf(kapaliYol, sizeof(kapaliYol), "%s/%016llX", KAPALI_MOD, (unsigned long long)tid);
    const char* kaynak = ac ? kapaliYol : acikYol;
    const char* hedef = ac ? acikYol : kapaliYol;
    struct stat st;
    if (stat(kaynak, &st) != 0 || !S_ISDIR(st.st_mode)) return hata(fd, 404, "Mod klasörü bulunamadı");
    if (stat(hedef, &st) == 0) return hata(fd, 409, "Hedefte aynı oyunun klasörü zaten var");
    mkdir(KAPALI_MOD, 0777);
    if (rename(kaynak, hedef) != 0) return hata(fd, 500, "Taşınamadı");
    return yanit(fd, 200, "application/json", "{\"tamam\":true}", 14, NULL);
}

static void baglantiIsle(int fd) {
    Istek r;
    const int okuma = istekOku(fd, &r);
    if (okuma < 0) return;
    if (okuma > 0) { hata(fd, okuma, "Geçersiz istek"); return; }
    g_sonEtkinlik = platformMs();

    const int get = !strcmp(r.yontem, "GET"), post = !strcmp(r.yontem, "POST");
    if (get && (!strcmp(r.rota, "/") || !strcmp(r.rota, "/index.html"))) {
        yanit(fd, 200, "text/html; charset=utf-8", ARAYUZ_HTML, ARAYUZ_HTML_BOYUT,
              "Content-Security-Policy: default-src 'self'; img-src 'self' blob: data:; media-src 'self'; "
              "style-src 'self' 'unsafe-inline'; script-src 'self' 'unsafe-inline'; frame-ancestors 'none'\r\n");
        return;
    }
    if (get && (!strcmp(r.rota, "/apple-touch-icon.png") || !strcmp(r.rota, "/apple-touch-icon-precomposed.png")
                || !strcmp(r.rota, "/ikon.png"))) {
        yanit(fd, 200, "image/png", ARAYUZ_IKON, ARAYUZ_IKON_BOYUT, "Cache-Control: public, max-age=604800\r\n");
        return;
    }
    if (post && !strcmp(r.rota, "/api/giris")) { rGiris(fd, &r); return; }
    if (post && !strcmp(r.rota, "/api/cikis")) { rCikis(fd); return; }

    if (!oturumVar(&r)) { hata(fd, 401, "Giriş gerekli"); return; }

    if (get && !strcmp(r.rota, "/api/durum")) rDurum(fd);
    else if (get && !strcmp(r.rota, "/api/liste")) rListe(fd, &r);
    else if (get && !strcmp(r.rota, "/api/album")) rAlbum(fd, &r);
    else if (get && !strcmp(r.rota, "/indir")) rIndir(fd, &r);
    else if (post && !strcmp(r.rota, "/yukle")) rYukle(fd, &r);
    else if (post && !strcmp(r.rota, "/api/klasor")) rKlasor(fd, &r);
    else if (post && !strcmp(r.rota, "/api/sil")) rSil(fd, &r);
    else if (get && !strcmp(r.rota, "/api/oyunlar")) rOyunlar(fd);
    else if (get && !strcmp(r.rota, "/api/ikon")) rIkon(fd, &r);
    else if (get && !strcmp(r.rota, "/api/kayitlar")) rKayitlar(fd);
    else if (get && !strcmp(r.rota, "/api/kayit")) rKayit(fd, &r);
    else if (get && !strcmp(r.rota, "/api/gecmis")) rGecmis(fd);
    else if (get && !strcmp(r.rota, "/api/sistem")) rSistem(fd);
    else if (get && !strcmp(r.rota, "/api/ekran")) rEkran(fd);
    else if (get && !strcmp(r.rota, "/api/modlar")) rModlar(fd);
    else if (post && !strcmp(r.rota, "/api/mod")) rMod(fd, &r);
    else hata(fd, 404, "Bulunamadı");
}

// ─── Yerel durum (sLaunch widget'ı için) ─────────────────────────────────────
// Sadece 127.0.0.1'e bağlanır: Switch'in kendi içinden erişilir, ağdan erişilemez.
// PIN istemez ama yalnızca /durum'u (salt okunur JSON) verir; dosyalara dokunmaz.
// Mac bağlantısı kapalıyken de açıktır. Hareketsizlik sayacını etkilemez.
static void yerelIsle(int fd) {
    Istek r;
    const int okuma = istekOku(fd, &r);
    if (okuma < 0) return;
    if (okuma > 0) { hata(fd, okuma, "Geçersiz istek"); return; }
    if (!strcmp(r.yontem, "GET") && !strcmp(r.rota, "/durum")) rDurum(fd);
    else hata(fd, 404, "Bulunamadı");
}

// ─── switch.local (mDNS) ─────────────────────────────────────────────────────
// Mac'te http://switch.local:8080 yazınca IP aramadan bağlanılsın diye, sadece
// "switch.local" A sorgusuna Switch'in IP'siyle cevap veren küçük bir yanıtlayıcı.
// Sadece Mac bağlantısı açıkken çalışır.
static int mdnsAc(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    int bir = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &bir, sizeof(bir));
#ifdef SO_REUSEPORT
    setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &bir, sizeof(bir));
#endif
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(MDNS_PORT);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr*)&a, sizeof(a)) < 0) { close(s); return -1; }
#ifdef IP_ADD_MEMBERSHIP
    struct ip_mreq m;
    memset(&m, 0, sizeof(m));
    m.imr_multiaddr.s_addr = inet_addr("224.0.0.251");
    m.imr_interface.s_addr = htonl(INADDR_ANY);
    setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof(m)); // olmazsa sadece tekil sorgulara cevap verir
#endif
    return s;
}

// Sorgudaki adı okur ("switch" + "local" mi). Sıkıştırma işaretçisi görürse vazgeçer.
static int mdnsAdBizimMi(const unsigned char* b, size_t n, size_t* o) {
    static const char* parca[] = { MDNS_AD, "local" };
    int i = 0, eslesme = 1;
    while (*o < n) {
        const unsigned uz = b[*o];
        if (uz == 0) { ++*o; return eslesme && i == 2; }
        if (uz & 0xC0) return -1;
        if (*o + 1 + uz > n) return -1;
        if (i >= 2 || strlen(parca[i]) != uz || strncasecmp((const char*)b + *o + 1, parca[i], uz) != 0) eslesme = 0;
        ++i;
        *o += 1 + uz;
    }
    return -1;
}

static void mdnsIsle(int s) {
    unsigned char b[512];
    struct sockaddr_in kim;
    socklen_t kl = sizeof(kim);
    const ssize_t n = recvfrom(s, b, sizeof(b), 0, (struct sockaddr*)&kim, &kl);
    if (n < 12) return;
    if (b[2] & 0x80) return;                         // cevap, sorgu değil
    const unsigned soru = (unsigned)(b[4] << 8 | b[5]);
    if (soru == 0 || soru > 16) return;
    size_t o = 12, soruBas = 12, soruSon = 0;
    int bulundu = 0, tekil = 0;
    for (unsigned q = 0; q < soru; ++q) {
        const size_t bas = o;
        const int ad = mdnsAdBizimMi(b, (size_t)n, &o);
        if (ad < 0 || o + 4 > (size_t)n) return;
        const unsigned tur = (unsigned)(b[o] << 8 | b[o + 1]);
        const unsigned sinif = (unsigned)(b[o + 2] << 8 | b[o + 3]);
        o += 4;
        if (ad && (tur == 1 || tur == 255) && (sinif & 0x7FFF) == 1) {
            bulundu = 1; soruBas = bas; soruSon = o;
            if (sinif & 0x8000) tekil = 1;
        }
    }
    if (!bulundu) return;
    const uint32_t ip = platformIp();
    if (!ip) return;

    // 5353 dışından gelen sorgu "eski tip" tekil sorgudur: kimliği ve soruyu geri koy
    const int eskiTip = kim.sin_port != htons(MDNS_PORT);
    unsigned char c[256];
    size_t k = 0;
    c[k++] = eskiTip ? b[0] : 0; c[k++] = eskiTip ? b[1] : 0;
    c[k++] = 0x84; c[k++] = 0x00;                    // yetkili cevap
    c[k++] = 0; c[k++] = eskiTip ? 1 : 0;            // soru sayısı
    c[k++] = 0; c[k++] = 1;                          // cevap sayısı
    c[k++] = 0; c[k++] = 0; c[k++] = 0; c[k++] = 0;
    if (eskiTip) {
        if (soruSon - soruBas > 128) return;
        memcpy(c + k, b + soruBas, soruSon - soruBas);
        k += soruSon - soruBas;
    }
    c[k++] = (unsigned char)strlen(MDNS_AD);
    memcpy(c + k, MDNS_AD, strlen(MDNS_AD)); k += strlen(MDNS_AD);
    c[k++] = 5; memcpy(c + k, "local", 5); k += 5; c[k++] = 0;
    c[k++] = 0; c[k++] = 1;                          // A
    c[k++] = eskiTip ? 0x00 : 0x80; c[k++] = 1;      // IN (+ önbelleği yenile)
    c[k++] = 0; c[k++] = 0; c[k++] = 0; c[k++] = 120; // TTL 120 sn
    c[k++] = 0; c[k++] = 4;
    memcpy(c + k, &ip, 4); k += 4;                   // ağ bayt sırasında

    struct sockaddr_in hedef = kim;
    if (!eskiTip && !tekil) {
        memset(&hedef, 0, sizeof(hedef));
        hedef.sin_family = AF_INET;
        hedef.sin_port = htons(MDNS_PORT);
        hedef.sin_addr.s_addr = inet_addr("224.0.0.251");
    }
    sendto(s, c, k, 0, (struct sockaddr*)&hedef, sizeof(hedef));
}

// ─── Dinleyici ve ana döngü ──────────────────────────────────────────────────
static int dinleyiciAc(int port, uint32_t adres) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    int bir = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &bir, sizeof(bir));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(adres);
    if (bind(s, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(s, 8) != 0) {
        close(s);
        return -1;
    }
    return s;
}

static time_t ayarZamani(void) {
    struct stat st;
    return stat(KMAG_AYAR, &st) == 0 ? st.st_mtime : 0;
}

typedef struct { int fd; int yerel; uint64_t zaman; } Bekleyen;
static Bekleyen g_bek[BEKLEYEN_MAKS];
static int g_bekN = 0;

static void bekleyenSil(int i) {
    memmove(&g_bek[i], &g_bek[i + 1], (size_t)(g_bekN - i - 1) * sizeof(Bekleyen));
    --g_bekN;
}

// Tarayıcılar sayfayı hızlandırmak için boş bağlantılar açar ve hiç istek göndermez.
// Bunları kabul edip bekleme listesine koyarız; sadece veri gelen bağlantıya hizmet
// ederiz. Böylece boş bir bağlantı sunucuyu 15 sn kilitlemez.
static void bekleyenEkle(int fd, int yerel, uint64_t simdi) {
    if (g_bekN == BEKLEYEN_MAKS) { close(g_bek[0].fd); bekleyenSil(0); }
    g_bek[g_bekN++] = (Bekleyen){ .fd = fd, .yerel = yerel, .zaman = simdi };
}

void sunucuDongusu(volatile bool* dur) {
    int dinleyici = -1, yerel = -1, mdns = -1;
    kmagAyarOku(&g_ayar);
    tokenHazirla();
    time_t sonZaman = ayarZamani();
    uint64_t sonKontrol = platformMs(), sonZorla = sonKontrol;
    uint64_t uzakDeneme = 0, yerelDeneme = 0, mdnsDeneme = 0;

    while (!dur || !*dur) {
        const uint64_t simdi = platformMs();
        if (simdi - sonKontrol >= 1000) {
            sonKontrol = simdi;
            const time_t z = ayarZamani();
            const int zorla = simdi - sonZorla >= 5000;
            if (z != sonZaman || zorla) {
                sonZaman = z;
                if (zorla) sonZorla = simdi;
                const int eskiPort = g_ayar.port, eskiAcik = g_ayar.acik;
                kmagAyarOku(&g_ayar);
                if (strcmp(g_tokenPin, g_ayar.pin) != 0) tokenYenile(); // PIN değişti: oturumlar düşer
                if (dinleyici >= 0 && (g_ayar.port != eskiPort || !g_ayar.acik)) { close(dinleyici); dinleyici = -1; }
                if (g_ayar.acik && !eskiAcik) g_sonEtkinlik = simdi;
            }
        }

        bakim(simdi);

        // Yerel durum dinleyicisi: her zaman açık, açılamazsa 5 sn'de bir yeniden dener
        if (yerel < 0 && (yerelDeneme == 0 || simdi - yerelDeneme >= 5000)) {
            yerelDeneme = simdi;
            yerel = dinleyiciAc(KMAG_YEREL_PORT, INADDR_LOOPBACK);
        }

        const int uzakAcik = g_ayar.acik && strlen(g_ayar.pin) == 6;
        if (!uzakAcik) {
            if (dinleyici >= 0) { close(dinleyici); dinleyici = -1; }
            if (mdns >= 0) { close(mdns); mdns = -1; }
            for (int i = g_bekN - 1; i >= 0; --i)
                if (!g_bek[i].yerel) { close(g_bek[i].fd); bekleyenSil(i); }
        }

        // Hareketsizlikte kendini kapat
        if (uzakAcik && g_ayar.otokapat > 0 && simdi - g_sonEtkinlik > (uint64_t)g_ayar.otokapat * 60000ULL) {
            g_ayar.acik = 0;
            kmagAyarYaz(&g_ayar);
            sonZaman = ayarZamani();
            continue;
        }

        if (uzakAcik && dinleyici < 0 && (uzakDeneme == 0 || simdi - uzakDeneme >= 2000)) {
            uzakDeneme = simdi;
            dinleyici = dinleyiciAc(g_ayar.port, INADDR_ANY);
            if (dinleyici >= 0) g_sonEtkinlik = simdi;
        }
        if (uzakAcik && mdns < 0 && (mdnsDeneme == 0 || simdi - mdnsDeneme >= 10000)) {
            mdnsDeneme = simdi;
            mdns = mdnsAc();
        }

        // Çok bekleyen boş bağlantıları kapat
        for (int i = g_bekN - 1; i >= 0; --i)
            if (simdi - g_bek[i].zaman > BEKLEYEN_SURE) { close(g_bek[i].fd); bekleyenSil(i); }

        enum { T_UZAK, T_YEREL, T_MDNS, T_BEK };
        struct pollfd p[3 + BEKLEYEN_MAKS];
        int tur[3 + BEKLEYEN_MAKS], bekFd[3 + BEKLEYEN_MAKS];
        int n = 0;
        if (dinleyici >= 0) { p[n] = (struct pollfd){ .fd = dinleyici, .events = POLLIN }; tur[n++] = T_UZAK; }
        if (yerel >= 0)     { p[n] = (struct pollfd){ .fd = yerel,     .events = POLLIN }; tur[n++] = T_YEREL; }
        if (mdns >= 0)      { p[n] = (struct pollfd){ .fd = mdns,      .events = POLLIN }; tur[n++] = T_MDNS; }
        for (int i = 0; i < g_bekN; ++i) {
            p[n] = (struct pollfd){ .fd = g_bek[i].fd, .events = POLLIN };
            bekFd[n] = g_bek[i].fd; tur[n++] = T_BEK;
        }
        if (n == 0) { platformUyu(1000); continue; }

        const int r = poll(p, n, 1000);
        if (r < 0) {
            if (errno != EINTR) {
                if (dinleyici >= 0) { close(dinleyici); dinleyici = -1; }
                if (yerel >= 0) { close(yerel); yerel = -1; }
                if (mdns >= 0) { close(mdns); mdns = -1; }
                platformUyu(1000);
            }
            continue;
        }
        if (r == 0) continue;

        for (int i = 0; i < n; ++i) {
            if (!p[i].revents) continue;
            const int hataVar = (p[i].revents & (POLLERR | POLLNVAL)) != 0;
            if (tur[i] == T_UZAK || tur[i] == T_YEREL) {
                int* d = tur[i] == T_UZAK ? &dinleyici : &yerel;
                if (*d < 0) continue;
                if (hataVar || (p[i].revents & POLLHUP)) { close(*d); *d = -1; continue; } // uykudan sonra yeniden açılır
                const int c = accept(*d, NULL, NULL);
                if (c < 0) {
                    if (errno != EINTR && errno != EAGAIN) { close(*d); *d = -1; }
                    continue;
                }
                bekleyenEkle(c, tur[i] == T_YEREL, simdi);
            } else if (tur[i] == T_MDNS) {
                if (mdns < 0) continue;
                if (hataVar) { close(mdns); mdns = -1; continue; }
                mdnsIsle(mdns);
            } else {
                int j = 0;
                while (j < g_bekN && g_bek[j].fd != bekFd[i]) ++j;
                if (j == g_bekN) continue;                 // bu turda kapatıldı
                const Bekleyen b = g_bek[j];
                bekleyenSil(j);
                if (!hataVar && (p[i].revents & POLLIN)) {
                    if (b.yerel) yerelIsle(b.fd);
                    else baglantiIsle(b.fd);
                    shutdown(b.fd, SHUT_WR);
                }
                close(b.fd);
            }
        }
    }
    for (int i = 0; i < g_bekN; ++i) close(g_bek[i].fd);
    g_bekN = 0;
    sarjSiniriUygula(1); // çıkarken şarjı asla kapalı bırakma
    if (dinleyici >= 0) close(dinleyici);
    if (yerel >= 0) close(yerel);
    if (mdns >= 0) close(mdns);
}

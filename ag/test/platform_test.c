// Bilgisayarda test için sahte platform: sunucu.c'yi Linux/macOS'ta çalıştırır.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include "platform.h"
#include "sunucu.h"

uint64_t platformMs(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000ULL + (uint64_t)t.tv_nsec / 1000000ULL;
}
void platformUyu(unsigned ms) { usleep(ms * 1000); }
uint32_t platformIp(void) { return htonl(0x7F000001); } // 127.0.0.1
void platformRastgele(void* buf, size_t n) {
    FILE* f = fopen("/dev/urandom", "rb");
    if (f) { if (fread(buf, 1, n, f) != n) memset(buf, 7, n); fclose(f); }
}
void platformDurum(KmDurum* d) {
    d->pilOk = true; d->pil = 72; d->sarj = false;
    d->socOk = true; d->soc = 48.6f; d->pcbOk = true; d->pcb = 41.0f;
    d->fanOk = true; d->fan = 52.0f;
    d->saatOk = true; d->cpu = 1224; d->gpu = 460; d->mem = 1600; d->ram = 381; d->guc = -6.1f;
    d->tid = 0x0100535012974000ULL;
    snprintf(d->oyun, sizeof(d->oyun), "Hades \"test\" <b>");
    d->pilSaglik = 95;
    static int sayac = 0;
    ++sayac;
    d->soc = 42.0f + (float)((sayac * 7) % 23);
    d->tid = (sayac / 12) % 2 ? 0x01006F8002326000ULL : 0x0100535012974000ULL;
    d->guc = d->tid == 0x0100535012974000ULL ? -7.2f : -4.1f;
    int pil, takili, etkin;
    if (platformSarjDurumu(&pil, &takili, &etkin)) { d->pil = pil; d->sarj = takili; if (takili) d->guc = etkin ? 9.5f : 0.1f; }
}

int64_t platformZaman(void) { return (int64_t)time(NULL); }

// ─── Sahte oyunlar ve kayıtlar ───────────────────────────────────────────────
static const KmOyun OYUNLAR[] = {
    { 0x0100535012974000ULL, 2460, 87, 1700000000, 1765000000 },
    { 0x01006F8002326000ULL, 95, 4, 1760000000, 1764000000 },
    { 0x0100000000010000ULL, 0, 0, 0, 0 },
};
int platformOyunlar(KmOyun* v, int maks) {
    int n = 0;
    for (size_t i = 0; i < sizeof(OYUNLAR) / sizeof(OYUNLAR[0]) && n < maks; ++i) v[n++] = OYUNLAR[i];
    return n;
}
int platformOyunAdi(uint64_t tid, char* ad, size_t maks) {
    if (tid == 0x0100535012974000ULL) { snprintf(ad, maks, "Hades"); return 1; }
    if (tid == 0x01006F8002326000ULL) { snprintf(ad, maks, "Animal Crossing: New Horizons"); return 1; }
    return 0;
}
static int dosyaOku(const char* yol, unsigned char** veri, size_t* boyut) {
    FILE* f = fopen(yol, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    *veri = malloc((size_t)n);
    *boyut = fread(*veri, 1, (size_t)n, f);
    fclose(f);
    return 1;
}
int platformOyunIkon(uint64_t tid, unsigned char** jpeg, size_t* boyut) {
    char yol[128];
    snprintf(yol, sizeof(yol), KM_KOK "/test-ikon/%016llX.jpg", (unsigned long long)tid);
    if (dosyaOku(yol, jpeg, boyut)) return 1;
    if (tid != 0x0100535012974000ULL) return 0;
    static const unsigned char sahte[] = { 0xFF, 0xD8, 0xFF, 0xE0, 'i', 'k', 'o', 'n', 0xFF, 0xD9 };
    *jpeg = malloc(sizeof(sahte));
    memcpy(*jpeg, sahte, sizeof(sahte));
    *boyut = sizeof(sahte);
    return 1;
}
int platformKayitlar(KmKayit* v, int maks) {
    if (maks < 2) return 0;
    memset(v, 0, 2 * sizeof(KmKayit));
    v[0].tid = 0x0100535012974000ULL; v[0].uid[0] = 0x1111222233334444ULL; v[0].uid[1] = 0x5555666677778888ULL;
    snprintf(v[0].kullanici, sizeof(v[0].kullanici), "Talha"); v[0].boyut = 4 << 20;
    v[1].tid = 0x01006F8002326000ULL; v[1].uid[0] = 0x1111222233334444ULL; v[1].uid[1] = 0x5555666677778888ULL;
    snprintf(v[1].kullanici, sizeof(v[1].kullanici), "Talha"); v[1].boyut = 16 << 20;
    return 2;
}
const char* platformKayitAc(uint64_t tid, const uint64_t uid[2]) {
    (void)uid;
    static char yol[128];
    snprintf(yol, sizeof(yol), KM_KOK "/kayit/%016llX/", (unsigned long long)tid);
    DIR* d = opendir(yol);
    if (!d) return NULL;
    closedir(d);
    return yol;
}
void platformKayitKapat(void) {}

// Şarj: KM_KOK/pil.txt = "yuzde takili"; şarj izni bellekte tutulur
static int g_etkin = 1;
int platformSarjDurumu(int* pil, int* takili, int* etkin) {
    FILE* f = fopen(KM_KOK "/pil.txt", "r");
    if (!f) return 0;
    const int ok = fscanf(f, "%d %d", pil, takili) == 2;
    fclose(f);
    *etkin = g_etkin;
    return ok;
}
int platformSarjAyarla(int etkin) {
    g_etkin = etkin;
    FILE* f = fopen(KM_KOK "/sarj-log.txt", "a");
    if (f) { fprintf(f, "%s\n", etkin ? "ac" : "kapat"); fclose(f); }
    return 1;
}
void platformSistem(KmSistem* s) {
    s->emummc = 1; s->internet = 1;
    snprintf(s->ams, sizeof(s->ams), "1.11.2");
    snprintf(s->fw, sizeof(s->fw), "20.1.5");
    s->sdBos = 40LL << 30; s->sdToplam = 128LL << 30;
}
int platformEkran(unsigned char** jpeg, size_t* boyut) {
    if (dosyaOku(KM_KOK "/test-ekran.jpg", jpeg, boyut)) return 1;
    return platformOyunIkon(0x0100535012974000ULL, jpeg, boyut);
}
int main(void) { sunucuDongusu(NULL); return 0; }
void platformKapat(void) {}

// km-ag: sunucunun platforma bağlı parçaları.
// Switch'te platform_switch.c, bilgisayarda test için test/platform_test.c sağlar.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    bool  pilOk;   int pil; bool sarj;
    bool  socOk;   float soc;
    bool  pcbOk;   float pcb;
    bool  fanOk;   float fan;        // %
    bool  saatOk;  unsigned cpu, gpu, mem; int ram; float guc; // MHz, ‰, W
    uint64_t tid;  char oyun[96];
    int   pilSaglik;                 // % (0 = bilinmiyor)
} KmDurum;

void     platformDurum(KmDurum* d);
void     platformRastgele(void* buf, size_t n);
uint64_t platformMs(void);          // monoton milisaniye
int64_t  platformZaman(void);       // POSIX saniye (Switch saati)
void     platformUyu(unsigned ms);
uint32_t platformIp(void);          // Wi-Fi IP adresi (ağ bayt sırası), yoksa 0

// ─── Oyunlar ve kayıtlar ─────────────────────────────────────────────────────
typedef struct {
    uint64_t tid;
    uint64_t dakika;     // toplam oynama
    uint32_t acilis;
    int64_t  ilk, son;   // POSIX saniye, 0 = hiç
} KmOyun;

typedef struct {
    uint64_t tid;
    uint64_t uid[2];
    char     kullanici[40];
    int64_t  boyut;      // bayt (ham kayıt görüntüsü)
} KmKayit;

int  platformOyunlar(KmOyun* v, int maks);                          // yüklü oyunlar; adet
int  platformOyunAdi(uint64_t tid, char* ad, size_t maks);          // 1 = bulundu
int  platformOyunIkon(uint64_t tid, unsigned char** jpeg, size_t* boyut); // malloc'lu; 1 = bulundu
int  platformKayitlar(KmKayit* v, int maks);                        // kullanıcı kayıtları; adet
const char* platformKayitAc(uint64_t tid, const uint64_t uid[2]);   // salt okunur kök ("kayit:/"), NULL = açılamadı
void platformKayitKapat(void);

// ─── Pil ve sistem ───────────────────────────────────────────────────────────
// Şarj sınırı için: takılı = şarj aleti bağlı, etkin = pil şarjına izin var
int  platformSarjDurumu(int* pil, int* takili, int* etkin);         // 1 = okundu
int  platformSarjAyarla(int etkin);                                 // 1 = başarılı

typedef struct {
    int  emummc;         // 1 = emuMMC, 0 = sysMMC, -1 = bilinmiyor
    int  internet;
    char ams[24];        // "1.11.2"
    char fw[24];         // "20.1.5"
    int64_t sdBos, sdToplam;
} KmSistem;
void platformSistem(KmSistem* s);

int  platformEkran(unsigned char** jpeg, size_t* boyut);            // malloc'lu; 1 = alındı
void platformKapat(void);                                           // ilk kullanımda açılan servisleri kapatır

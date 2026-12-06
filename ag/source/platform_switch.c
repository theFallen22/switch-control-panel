// km-ag: Switch'e özel parçalar (durum bilgisi, rastgele sayı, zaman)
#include <switch.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include <sysclk.h>
#include <sysclk/client/ipc.h>

#include "platform.h"
#include "pwm_fan.h"

#define QLAUNCH_TID   0x0100000000001000ULL
#define DURUM_DOSYASI "sdmc:/config/kontrol-merkezi/durum.ini"

static bool      g_sysclk = false;
static uint64_t  g_sysclkDeneme = 0;
static TsSession g_tsSoc, g_tsPcb;
static bool      g_tsSocAcik = false, g_tsPcbAcik = false;

uint64_t platformMs(void) { return armTicksToNs(armGetSystemTick()) / 1000000ULL; }
void platformUyu(unsigned ms) { svcSleepThread((u64)ms * 1000000ULL); }

uint32_t platformIp(void) {
    u32 ip = 0;
    if (R_FAILED(nifmGetCurrentIpAddress(&ip))) return 0;
    return ip; // libnx in_addr.s_addr ile aynı (ağ) sırasında verir
}
void platformRastgele(void* buf, size_t n) { randomGet(buf, n); }

static bool sicaklik(TsSession* s, bool* acik, u32 kod, TsLocation eski, float* c) {
    if (hosversionAtLeast(10, 0, 0)) {
        if (!*acik) *acik = R_SUCCEEDED(tsOpenSession(s, kod));
        if (!*acik) return false;
        if (R_FAILED(tsSessionGetTemperature(s, c))) { tsSessionClose(s); *acik = false; return false; }
        return true;
    }
    s32 mc = 0;
    if (R_FAILED(tsGetTemperatureMilliC(eski, &mc))) return false;
    *c = mc / 1000.0f;
    return true;
}

// sys-clk açılışta bizden sonra başlayabilir: 10 sn'de bir yeniden dene
static void sysclkBaglan(void) {
    if (g_sysclk) return;
    const uint64_t simdi = platformMs();
    if (g_sysclkDeneme && simdi - g_sysclkDeneme < 10000) return;
    g_sysclkDeneme = simdi;
    if (!sysclkIpcRunning() || R_FAILED(sysclkIpcInitialize())) return;
    u32 api = 0;
    if (R_SUCCEEDED(sysclkIpcGetAPIVersion(&api)) && api == SYSCLK_IPC_API_VERSION) g_sysclk = true;
    else sysclkIpcExit();
}

// Overlay, son görülen oyunun adını durum.ini'ye yazar; ns servisini burada açmayız (bellek)
static void oyunAdi(uint64_t tid, char* out, size_t maks) {
    out[0] = '\0';
    if (!tid) return;
    FILE* f = fopen(DURUM_DOSYASI, "r");
    if (!f) return;
    char satir[160];
    uint64_t dosyaTid = 0;
    char ad[128] = "";
    while (fgets(satir, sizeof(satir), f)) {
        satir[strcspn(satir, "\r\n")] = '\0';
        if (!strncmp(satir, "son_oyun=", 9)) dosyaTid = strtoull(satir + 9, NULL, 16);
        else if (!strncmp(satir, "son_oyun_adi=", 13)) snprintf(ad, sizeof(ad), "%s", satir + 13);
    }
    fclose(f);
    if (dosyaTid == tid) snprintf(out, maks, "%s", ad);
}

void platformDurum(KmDurum* d) {
    u32 yuzde = 0;
    if (R_SUCCEEDED(psmGetBatteryChargePercentage(&yuzde))) { d->pilOk = true; d->pil = (int)yuzde; }
    PsmChargerType sarj = PsmChargerType_Unconnected;
    if (R_SUCCEEDED(psmGetChargerType(&sarj))) d->sarj = sarj != PsmChargerType_Unconnected;

    d->socOk = sicaklik(&g_tsSoc, &g_tsSocAcik, TsDeviceCode_LocationExternal, TsLocation_External, &d->soc);
    d->pcbOk = sicaklik(&g_tsPcb, &g_tsPcbAcik, TsDeviceCode_LocationInternal, TsLocation_Internal, &d->pcb);

    double fan = 0.0;
    if (!pwmFanYuzde(&fan)) { pwmFanAc(0x3D000001u); d->fanOk = pwmFanYuzde(&fan); }
    else d->fanOk = true;
    d->fan = (float)fan;

    sysclkBaglan();
    if (g_sysclk) {
        SysClkContext c;
        if (R_SUCCEEDED(sysclkIpcGetCurrentContext(&c))) {
            d->saatOk = true;
            d->cpu = (c.realFreqs[SysClkModule_CPU] ? c.realFreqs[SysClkModule_CPU] : c.freqs[SysClkModule_CPU]) / 1000000;
            d->gpu = (c.realFreqs[SysClkModule_GPU] ? c.realFreqs[SysClkModule_GPU] : c.freqs[SysClkModule_GPU]) / 1000000;
            d->mem = (c.realFreqs[SysClkModule_MEM] ? c.realFreqs[SysClkModule_MEM] : c.freqs[SysClkModule_MEM]) / 1000000;
            d->ram = (int)c.ramLoad[SysClkRamLoad_All];
            d->guc = c.power[SysClkPowerSensor_Avg] / 1000.0f;
            d->tid = c.applicationId;
        } else {
            sysclkIpcExit();
            g_sysclk = false;
        }
    }
    if (!d->tid) {
        u64 pid = 0, tid = 0;
        if (R_SUCCEEDED(pmdmntGetApplicationProcessId(&pid)) && R_SUCCEEDED(pmdmntGetProgramId(&tid, pid))) d->tid = tid;
    }
    if (d->tid == QLAUNCH_TID) d->tid = 0;
    oyunAdi(d->tid, d->oyun, sizeof(d->oyun));
    double yas = 0.0;
    if (R_SUCCEEDED(psmGetBatteryAgePercentage(&yas)) && yas > 0.0) d->pilSaglik = (int)(yas + 0.5);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Oyunlar, kayıtlar, şarj, sistem, ekran
// ═════════════════════════════════════════════════════════════════════════════
int64_t platformZaman(void) {
    u64 t = 0;
    if (R_FAILED(timeGetCurrentTime(TimeType_UserSystemClock, &t))) return 0;
    return (int64_t)t;
}

// Bu servisler sadece Mac sayfası oyunları açınca gerekir: açılışta beklemesinler diye
// ilk kullanımda açılır
static bool g_ns = false, g_pdm = false, g_acc = false;
static bool nsHazir(void)  { if (!g_ns)  g_ns  = R_SUCCEEDED(nsInitialize()); return g_ns; }
static bool pdmHazir(void) { if (!g_pdm) g_pdm = R_SUCCEEDED(pdmqryInitialize()); return g_pdm; }
static bool accHazir(void) { if (!g_acc) g_acc = R_SUCCEEDED(accountInitialize(AccountServiceType_System)); return g_acc; }

void platformKapat(void) {
    platformKayitKapat();
    if (g_acc) accountExit();
    if (g_pdm) pdmqryExit();
    if (g_ns)  nsExit();
    g_acc = g_pdm = g_ns = false;
}

int platformOyunlar(KmOyun* v, int maks) {
    if (!nsHazir()) return 0;
    const bool pdm = pdmHazir();
    NsApplicationRecord kayit[32];
    s32 ofs = 0, adet = 0;
    while (adet < maks) {
        s32 n = 0;
        if (R_FAILED(nsListApplicationRecord(kayit, 32, ofs, &n)) || n <= 0) break;
        for (s32 i = 0; i < n && adet < maks; ++i) {
            KmOyun* o = &v[adet++];
            memset(o, 0, sizeof(*o));
            o->tid = kayit[i].application_id;
            PdmPlayStatistics st;
            memset(&st, 0, sizeof(st));
            if (pdm && R_SUCCEEDED(pdmqryQueryPlayStatisticsByApplicationId(o->tid, false, &st))) {
                o->dakika = st.playtime / 60000000000ULL;
                o->acilis = st.total_launches;
                o->ilk = (int64_t)st.first_timestamp_user;
                o->son = (int64_t)st.last_timestamp_user;
            }
        }
        ofs += n;
    }
    return adet;
}

static NsApplicationControlData* kontrolVerisi(uint64_t tid, u64* boyut) {
    if (!nsHazir()) return NULL;
    NsApplicationControlData* veri = malloc(sizeof(NsApplicationControlData));
    if (!veri) return NULL;
    *boyut = 0;
    if (R_FAILED(nsGetApplicationControlData(NsApplicationControlSource_Storage, tid, veri, sizeof(*veri), boyut))
        || *boyut < sizeof(NacpStruct)) {
        free(veri);
        return NULL;
    }
    return veri;
}

int platformOyunAdi(uint64_t tid, char* ad, size_t maks) {
    u64 boyut = 0;
    NsApplicationControlData* veri = kontrolVerisi(tid, &boyut);
    if (!veri) return 0;
    NacpLanguageEntry* dil = NULL;
    int ok = 0;
    if (R_SUCCEEDED(nacpGetLanguageEntry(&veri->nacp, &dil)) && dil && dil->name[0]) {
        snprintf(ad, maks, "%.*s", (int)sizeof(dil->name), dil->name);
        ok = 1;
    }
    free(veri);
    return ok;
}

int platformOyunIkon(uint64_t tid, unsigned char** jpeg, size_t* boyut) {
    u64 toplam = 0;
    NsApplicationControlData* veri = kontrolVerisi(tid, &toplam);
    if (!veri) return 0;
    const size_t ikon = (size_t)(toplam - sizeof(NacpStruct));
    int ok = 0;
    if (ikon > 0 && ikon <= sizeof(veri->icon)) {
        *jpeg = malloc(ikon);
        if (*jpeg) { memcpy(*jpeg, veri->icon, ikon); *boyut = ikon; ok = 1; }
    }
    free(veri);
    return ok;
}

// Kullanıcı adları: az sayıda hesap var, bir kez okunur
typedef struct { AccountUid uid; char ad[40]; } Kullanici;
static Kullanici g_kullanicilar[8];
static s32 g_kullaniciN = -1;

static const char* kullaniciAdi(AccountUid uid) {
    if (g_kullaniciN < 0 && accHazir()) {
        g_kullaniciN = 0;
        AccountUid uidler[8];
        s32 n = 0;
        if (R_SUCCEEDED(accountListAllUsers(uidler, 8, &n))) {
            for (s32 i = 0; i < n && i < 8; ++i) {
                Kullanici* k = &g_kullanicilar[g_kullaniciN++];
                k->uid = uidler[i];
                snprintf(k->ad, sizeof(k->ad), "Kullanıcı %d", (int)i + 1);
                AccountProfile p;
                if (R_SUCCEEDED(accountGetProfile(&p, uidler[i]))) {
                    AccountProfileBase b;
                    memset(&b, 0, sizeof(b));
                    if (R_SUCCEEDED(accountProfileGet(&p, NULL, &b)) && b.nickname[0])
                        snprintf(k->ad, sizeof(k->ad), "%.*s", (int)sizeof(b.nickname), b.nickname);
                    accountProfileClose(&p);
                }
            }
        }
    }
    for (s32 i = 0; i < g_kullaniciN; ++i)
        if (!memcmp(&g_kullanicilar[i].uid, &uid, sizeof(uid))) return g_kullanicilar[i].ad;
    return "?";
}

int platformKayitlar(KmKayit* v, int maks) {
    FsSaveDataInfoReader r;
    if (R_FAILED(fsOpenSaveDataInfoReader(&r, FsSaveDataSpaceId_User))) return 0;
    FsSaveDataInfo bilgi[16];
    int adet = 0;
    while (adet < maks) {
        s64 n = 0;
        if (R_FAILED(fsSaveDataInfoReaderRead(&r, bilgi, 16, &n)) || n <= 0) break;
        for (s64 i = 0; i < n && adet < maks; ++i) {
            if (bilgi[i].save_data_type != FsSaveDataType_Account || !bilgi[i].application_id) continue;
            KmKayit* k = &v[adet++];
            k->tid = bilgi[i].application_id;
            k->uid[0] = bilgi[i].uid.uid[0];
            k->uid[1] = bilgi[i].uid.uid[1];
            k->boyut = (int64_t)bilgi[i].size;
            snprintf(k->kullanici, sizeof(k->kullanici), "%s", kullaniciAdi(bilgi[i].uid));
        }
    }
    fsSaveDataInfoReaderClose(&r);
    return adet;
}

static bool g_kayitAcik = false;

const char* platformKayitAc(uint64_t tid, const uint64_t uid[2]) {
    if (g_kayitAcik) platformKayitKapat();
    AccountUid u;
    u.uid[0] = uid[0];
    u.uid[1] = uid[1];
    FsFileSystem fs;
    if (R_FAILED(fsOpen_SaveDataReadOnly(&fs, tid, u))) return NULL;
    if (fsdevMountDevice("kayit", fs) < 0) return NULL; // başarısızlıkta fs'i fsdev kapatır
    g_kayitAcik = true;
    return "kayit:/";
}

void platformKayitKapat(void) {
    if (!g_kayitAcik) return;
    fsdevUnmountDevice("kayit");
    g_kayitAcik = false;
}

int platformSarjDurumu(int* pil, int* takili, int* etkin) {
    u32 yuzde = 0;
    PsmChargerType tur = PsmChargerType_Unconnected;
    bool izin = true;
    if (R_FAILED(psmGetBatteryChargePercentage(&yuzde)) || R_FAILED(psmGetChargerType(&tur))
        || R_FAILED(psmIsBatteryChargingEnabled(&izin))) return 0;
    *pil = (int)yuzde;
    *takili = tur != PsmChargerType_Unconnected;
    *etkin = izin;
    return 1;
}

int platformSarjAyarla(int etkin) {
    return R_SUCCEEDED(etkin ? psmEnableBatteryCharging() : psmDisableBatteryCharging());
}

void platformSistem(KmSistem* s) {
    if (R_SUCCEEDED(splInitialize())) {
        u64 v = 0;
        if (R_SUCCEEDED(splGetConfig((SplConfigItem)65000, &v)))
            snprintf(s->ams, sizeof(s->ams), "%u.%u.%u", (unsigned)((v >> 56) & 0xFF), (unsigned)((v >> 48) & 0xFF), (unsigned)((v >> 40) & 0xFF));
        u64 emu = 0;
        if (R_SUCCEEDED(splGetConfig((SplConfigItem)65007, &emu))) s->emummc = emu != 0; // ExosphereEmummcType
        splExit();
    }
    const u32 h = hosversionGet();
    snprintf(s->fw, sizeof(s->fw), "%u.%u.%u", HOSVER_MAJOR(h), HOSVER_MINOR(h), HOSVER_MICRO(h));
    NifmInternetConnectionType tip;
    NifmInternetConnectionStatus durum;
    u32 guc = 0;
    s->internet = R_SUCCEEDED(nifmGetInternetConnectionStatus(&tip, &guc, &durum)) && durum == NifmInternetConnectionStatus_Connected;
    FsFileSystem* sd = fsdevGetDeviceFileSystem("sdmc");
    if (sd) {
        s64 bos = 0, toplam = 0;
        if (R_SUCCEEDED(fsFsGetFreeSpace(sd, "/", &bos)) && R_SUCCEEDED(fsFsGetTotalSpace(sd, "/", &toplam))) {
            s->sdBos = bos;
            s->sdToplam = toplam;
        }
    }
}

#define EKRAN_TAMPON 0x80000 // 512 KB: 1280x720 JPEG için yeter
int platformEkran(unsigned char** jpeg, size_t* boyut) {
    if (hosversionBefore(9, 0, 0)) return 0;
    static bool acik = false;
    if (!acik) acik = R_SUCCEEDED(capsscInitialize());
    if (!acik) return 0;
    unsigned char* b = malloc(EKRAN_TAMPON);
    if (!b) return 0;
    u64 n = 0;
    if (R_FAILED(capsscCaptureJpegScreenShot(&n, b, EKRAN_TAMPON, ViLayerStack_Default, 1000000000LL)) || n == 0 || n > EKRAN_TAMPON) {
        free(b);
        return 0;
    }
    unsigned char* kucuk = realloc(b, (size_t)n);
    *jpeg = kucuk ? kucuk : b;
    *boyut = (size_t)n;
    return 1;
}

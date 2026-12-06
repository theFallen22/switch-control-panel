// Şafak Nöbeti — Switch açıcısı
//
// Oyun bir web oyunu (tek HTML dosyası). Switch'te çalıştırmak için:
//   1. SD'deki /switch/safak-nobeti/oyun.html'i 127.0.0.1:18080 adresinden
//      veren küçük bir HTTP sunucusu arka planda başlar.
//   2. Switch'in kendi tarayıcısı (web applet) bu adresi tam ekran açar.
// Tarayıcı kapanınca sunucu durur ve uygulama çıkar.
//
// Tam tarayıcı (web applet) sadece "uygulama" olarak açılınca çalışır: R'ye basılı
// tutarak bir oyunu açınca gelen menüden başlatılmalı. Albüm'den (applet modu)
// açılırsa Wi-Fi giriş tarayıcısı denenir; o da olmazsa ne yapılacağı yazılır.
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <switch.h>

#define PORT    18080
#define KLASOR  "sdmc:/switch/safak-nobeti"
#define ANA     KLASOR "/oyun.html"
#define ADRES   "http://127.0.0.1:18080/"

static volatile bool g_dur = false;
static int g_dinleyici = -1;
static char g_tampon[64 * 1024];

static int tamGonder(int fd, const void* veri, size_t n) {
    const char* p = veri;
    while (n > 0) {
        ssize_t k = send(fd, p, n, 0);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        p += k; n -= (size_t)k;
    }
    return 0;
}

static const char* turBul(const char* yol) {
    const char* nokta = strrchr(yol, '.');
    if (!nokta) return "application/octet-stream";
    if (!strcasecmp(nokta, ".html")) return "text/html; charset=utf-8";
    if (!strcasecmp(nokta, ".js"))   return "application/javascript; charset=utf-8";
    if (!strcasecmp(nokta, ".css"))  return "text/css; charset=utf-8";
    if (!strcasecmp(nokta, ".png"))  return "image/png";
    if (!strcasecmp(nokta, ".jpg"))  return "image/jpeg";
    if (!strcasecmp(nokta, ".mp3"))  return "audio/mpeg";
    if (!strcasecmp(nokta, ".ogg"))  return "audio/ogg";
    if (!strcasecmp(nokta, ".json")) return "application/json";
    return "application/octet-stream";
}

static void cevapla(int fd, int kod, const char* metin) {
    char b[256];
    int n = snprintf(b, sizeof(b), "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     kod, kod == 404 ? "Not Found" : "Bad Request", strlen(metin), metin);
    tamGonder(fd, b, (size_t)n);
}

static void istegiIsle(int fd) {
    // İstek satırını oku: "GET /yol HTTP/1.1"
    char istek[2048];
    size_t n = 0;
    while (n < sizeof(istek) - 1) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 3000) <= 0) return;
        ssize_t k = recv(fd, istek + n, sizeof(istek) - 1 - n, 0);
        if (k <= 0) return;
        n += (size_t)k;
        istek[n] = '\0';
        if (strstr(istek, "\r\n\r\n")) break;
    }
    char yontem[8], yol[512];
    if (sscanf(istek, "%7s %511s", yontem, yol) != 2 || strcmp(yontem, "GET")) { cevapla(fd, 400, "?"); return; }
    char* soru = strchr(yol, '?');
    if (soru) *soru = '\0';
    if (strstr(yol, "..")) { cevapla(fd, 400, "?"); return; }

    char tam[640];
    if (!strcmp(yol, "/")) snprintf(tam, sizeof(tam), "%s", ANA);
    else snprintf(tam, sizeof(tam), "%s%s", KLASOR, yol);

    FILE* f = fopen(tam, "rb");
    if (!f) { cevapla(fd, 404, "Yok"); return; }
    fseek(f, 0, SEEK_END);
    long boyut = ftell(f);
    fseek(f, 0, SEEK_SET);
    char baslik[256];
    int bn = snprintf(baslik, sizeof(baslik),
        "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %ld\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n",
        turBul(tam), boyut);
    if (tamGonder(fd, baslik, (size_t)bn) == 0) {
        size_t k;
        while (!g_dur && (k = fread(g_tampon, 1, sizeof(g_tampon), f)) > 0)
            if (tamGonder(fd, g_tampon, k) < 0) break;
    }
    fclose(f);
}

static void sunucuIs(void* arg) {
    (void)arg;
    while (!g_dur) {
        struct pollfd p = { .fd = g_dinleyici, .events = POLLIN };
        if (poll(&p, 1, 200) <= 0) continue;
        int c = accept(g_dinleyici, NULL, NULL);
        if (c < 0) continue;
        istegiIsle(c);
        shutdown(c, SHUT_WR);
        close(c);
    }
}

static int dinleyiciAc(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    int bir = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &bir, sizeof(bir));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr*)&a, sizeof(a)) < 0 || listen(s, 8) < 0) { close(s); return -1; }
    return s;
}

static Result tarayiciAc(void) {
    const AppletType tur = appletGetAppletType();
    if (tur == AppletType_Application || tur == AppletType_SystemApplication) {
        WebCommonConfig c;
        Result rc = webPageCreate(&c, ADRES);
        if (R_FAILED(rc)) return rc;
        webConfigSetWhitelist(&c, "^http://127\\.0\\.0\\.1:18080/");
        webConfigSetFooter(&c, false);             // alt çubuk yok: tam ekran
        webConfigSetPointer(&c, false);            // imleç yok, dokunmatik
        webConfigSetTouchEnabledOnContents(&c, true);
        webConfigSetPageCache(&c, true);
        webConfigSetWebAudio(&c, true);
        webConfigSetMediaAutoPlay(&c, true);
        webConfigSetPageScrollIndicator(&c, false);
        webConfigSetBootLoadingIcon(&c, true);
        webConfigSetPageFade(&c, true);
        webConfigSetBootDisplayKind(&c, WebBootDisplayKind_Black);
        WebCommonReply cevap;
        return webConfigShow(&c, &cevap);
    }
    // Applet modu (Albüm): Wi-Fi giriş tarayıcısını dene. Bağlantı testi adresi
    // hiç başarılı olmayacak bir adres: başarılı olursa tarayıcı kendini kapatır.
    WebWifiConfig w;
    Uuid u;
    memset(&u, 0, sizeof(u));
    webWifiCreate(&w, ADRES "__baglanti_testi_yok", ADRES, u, 0);
    return webWifiShow(&w, NULL);
}

int main(int argc, char* argv[]) {
    (void)argc; (void)argv;
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    printf("\n  Safak Nobeti\n  ------------\n\n");
    consoleUpdate(NULL);

    bool hata = false;
    struct stat st;
    if (stat(ANA, &st) != 0) {
        printf("  Oyun dosyasi bulunamadi:\n  %s\n\n  oyun.html'i bu klasore kopyala.\n", ANA);
        hata = true;
    } else if (R_FAILED(socketInitializeDefault())) {
        printf("  Ag baslatilamadi.\n");
        hata = true;
    } else if ((g_dinleyici = dinleyiciAc()) < 0) {
        printf("  Yerel sunucu acilamadi (port %d).\n", PORT);
        hata = true;
    }

    if (!hata) {
        Thread t;
        threadCreate(&t, sunucuIs, NULL, NULL, 0x8000, 0x2C, -2);
        threadStart(&t);
        printf("  Oyun aciliyor...\n");
        consoleUpdate(NULL);

        const Result rc = tarayiciAc();

        g_dur = true;
        threadWaitForExit(&t);
        threadClose(&t);
        close(g_dinleyici);

        if (R_FAILED(rc)) {
            printf("\n  Tarayici acilamadi (hata 0x%X).\n\n", rc);
            if (appletGetAppletType() != AppletType_Application) {
                printf("  Bu uygulamayi Album'den degil, R tusuna basili\n");
                printf("  tutarak bir oyun acip gelen menuden baslat.\n");
            } else {
                printf("  Wi-Fi'nin acik ve bir aga bagli oldugundan emin ol.\n");
            }
            hata = true;
        }
    }

    if (hata) {
        printf("\n  Cikmak icin + tusuna bas.\n");
        while (appletMainLoop()) {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
            consoleUpdate(NULL);
        }
    }

    socketExit();
    consoleExit(NULL);
    return 0;
}

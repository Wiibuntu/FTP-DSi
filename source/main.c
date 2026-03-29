#include <nds.h>
#include <fat.h>
#include <dswifi9.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "assets_generated.h"
#include "ftp_server.h"

static PrintConsole topConsole;
static PrintConsole bottomConsole;
static char gIpText[64] = "IP: not connected";
static char gInitText[64] = "Booting...";
static bool gServerStarted = false;

static void initVideo(void) {
    videoSetMode(MODE_0_2D);
    videoSetModeSub(MODE_0_2D);
    vramSetBankA(VRAM_A_MAIN_BG);
    vramSetBankC(VRAM_C_SUB_BG);

    consoleInit(&topConsole, 0, BgType_Text4bpp, BgSize_T_256x256, 31, 0, true, true);
    consoleInit(&bottomConsole, 0, BgType_Text4bpp, BgSize_T_256x256, 31, 1, false, true);
}

static void drawTopScreen(void) {
    consoleSelect(&topConsole);
    iprintf("\x1b[2J");
    iprintf("\x1b[1;1H%s\n", APP_BANNER);
    iprintf("%s\n\n", APP_SUBTITLE);
    iprintf("%s\n", gInitText);
    iprintf("%s\n", gIpText);
    iprintf("Port: 21\n");
    iprintf("Sessions: %u\n\n", ftpServerGetSessionCount());
    iprintf("Status:\n%s\n\n", ftpServerGetStatusLine());
    iprintf("Client:\n%s\n", ftpServerGetClientLine());
}

static void drawBottomScreen(void) {
    consoleSelect(&bottomConsole);
    iprintf("\x1b[2J");
    iprintf("\x1b[1;1HControls\n\n");
    iprintf("START  Exit\n");
    iprintf("SELECT Refresh status\n\n");
    iprintf("FTP notes\n\n");
    iprintf("- Passive mode only\n");
    iprintf("- Anonymous login\n");
    iprintf("- Root path: sd:/ (falls back to fat:/)\n");
    iprintf("- Uses saved WFC settings\n");
}

static void setInitText(const char* text) {
    snprintf(gInitText, sizeof(gInitText), "%s", text);
    drawTopScreen();
}

static void updateIpText(void) {
    struct in_addr gateway, mask, dns1, dns2;
    struct in_addr ip = Wifi_GetIPInfo(&gateway, &mask, &dns1, &dns2);
    if (ip.s_addr != 0) {
        snprintf(gIpText, sizeof(gIpText), "IP: %s", inet_ntoa(ip));
    } else {
        snprintf(gIpText, sizeof(gIpText), "IP: waiting for DHCP");
    }
}

int main(void) {
    irqEnable(IRQ_VBLANK);
    initVideo();
    drawBottomScreen();

    setInitText("Initializing FAT...");
    if (!fatInitDefault()) {
        setInitText("FAT init failed");
        while (1) {
            scanKeys();
            if (keysDown() & KEY_START) break;
            swiWaitForVBlank();
        }
        return 1;
    }

    setInitText("Connecting WiFi...");
    if (!Wifi_InitDefault(WFC_CONNECT)) {
        setInitText("WiFi connect failed");
        while (1) {
            scanKeys();
            if (keysDown() & KEY_START) break;
            if (keysDown() & KEY_SELECT) drawTopScreen();
            swiWaitForVBlank();
        }
        return 1;
    }

    updateIpText();
    setInitText("Starting FTP server...");
    gServerStarted = ftpServerInit(21, "sd:/");
    if (!gServerStarted) {
        setInitText("FTP init failed");
    } else {
        setInitText("Ready");
    }

    while (1) {
        scanKeys();
        int down = keysDown();
        if (down & KEY_START) break;
        if (down & KEY_SELECT) {
            updateIpText();
            drawTopScreen();
        }

        if (gServerStarted) ftpServerPoll();
        updateIpText();
        drawTopScreen();
        swiWaitForVBlank();
    }

    if (gServerStarted) ftpServerShutdown();
    return 0;
}

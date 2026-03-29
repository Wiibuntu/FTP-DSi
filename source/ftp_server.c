#include "ftp_server.h"

#include <nds.h>
#include <fat.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <time.h>

#define FTP_MAX_PATH 512
#define FTP_LINE_MAX 512
#define FTP_IO_BUF 1024

typedef enum DataConnMode {
    DATA_MODE_NONE = 0,
    DATA_MODE_PASSIVE,
    DATA_MODE_ACTIVE
} DataConnMode;

static int gListenFd = -1;
static int gControlFd = -1;
static int gPassiveListenFd = -1;
static unsigned int gSessionCount = 0;

static char gRootPath[FTP_MAX_PATH];
static char gWorkingPath[FTP_MAX_PATH];
static char gRenameFrom[FTP_MAX_PATH];
static bool gHaveRenameFrom = false;
static bool gLoggedIn = false;
static bool gWantClose = false;
static char gStatusLine[128] = "Idle";
static char gClientLine[128] = "No client";
static char gRecvLine[FTP_LINE_MAX];
static int gRecvLen = 0;
static long gRestartOffset = 0;
static DataConnMode gDataMode = DATA_MODE_NONE;
static struct sockaddr_in gActiveDataAddr;

static void setNonBlocking(int fd) {
    if (fd < 0) return;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void closeFd(int* fd) {
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

static void ftpStatus(const char* text) {
    snprintf(gStatusLine, sizeof(gStatusLine), "%s", text ? text : "");
}

static void closePassiveSocket(void) {
    closeFd(&gPassiveListenFd);
}

static void clearDataMode(void) {
    closePassiveSocket();
    memset(&gActiveDataAddr, 0, sizeof(gActiveDataAddr));
    gDataMode = DATA_MODE_NONE;
}

static void resetClientState(void) {
    closeFd(&gControlFd);
    clearDataMode();
    gLoggedIn = false;
    gHaveRenameFrom = false;
    gWantClose = false;
    gRecvLen = 0;
    gRestartOffset = 0;
    snprintf(gWorkingPath, sizeof(gWorkingPath), "/");
    snprintf(gClientLine, sizeof(gClientLine), "No client");
    ftpStatus("Waiting for connection");
}

static void sendReplyRaw(const char* text) {
    if (gControlFd >= 0 && text) send(gControlFd, text, strlen(text), 0);
}

static void sendReply(int code, const char* text) {
    char buffer[FTP_LINE_MAX];
    snprintf(buffer, sizeof(buffer), "%d %s\r\n", code, text ? text : "");
    sendReplyRaw(buffer);
}

static void buildFsPath(const char* ftpPath, char* out, size_t outSize) {
    if (!ftpPath || ftpPath[0] != '/') ftpPath = "/";
    if (strcmp(ftpPath, "/") == 0) {
        snprintf(out, outSize, "%s", gRootPath);
    } else {
        snprintf(out, outSize, "%s%s", gRootPath, ftpPath + 1);
    }
}

static const char* skipListOptions(const char* arg) {
    if (!arg) return "";
    while (*arg == ' ') ++arg;
    while (*arg == '-') {
        while (*arg && *arg != ' ') ++arg;
        while (*arg == ' ') ++arg;
    }
    return arg;
}

static void normalizeFtpPath(const char* input, char* out, size_t outSize) {
    char temp[FTP_MAX_PATH];
    char stack[64][64];
    int count = 0;

    if (!input || !input[0]) {
        snprintf(out, outSize, "%s", gWorkingPath);
        return;
    }

    if (input[0] == '/') {
        snprintf(temp, sizeof(temp), "%s", input);
    } else if (strcmp(gWorkingPath, "/") == 0) {
        snprintf(temp, sizeof(temp), "/%s", input);
    } else {
        snprintf(temp, sizeof(temp), "%s/%s", gWorkingPath, input);
    }

    char copy[FTP_MAX_PATH];
    snprintf(copy, sizeof(copy), "%s", temp);

    char* tok = strtok(copy, "/");
    while (tok) {
        if (strcmp(tok, ".") == 0 || tok[0] == '\0') {
        } else if (strcmp(tok, "..") == 0) {
            if (count > 0) count--;
        } else if (count < (int)(sizeof(stack) / sizeof(stack[0]))) {
            snprintf(stack[count], sizeof(stack[count]), "%s", tok);
            count++;
        }
        tok = strtok(NULL, "/");
    }

    out[0] = '/';
    out[1] = '\0';
    for (int i = 0; i < count; ++i) {
        size_t curLen = strlen(out);
        size_t segLen = strlen(stack[i]);
        if (curLen + segLen + 2 >= outSize) break;
        if (curLen > 1) strcat(out, "/");
        strcat(out, stack[i]);
    }
}

static bool fileExists(const char* fsPath) {
    struct stat st;
    return stat(fsPath, &st) == 0;
}

static bool directoryExists(const char* fsPath) {
    struct stat st;
    return stat(fsPath, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool parentDirectoryExists(const char* fsPath) {
    char parent[FTP_MAX_PATH];
    snprintf(parent, sizeof(parent), "%s", fsPath);

    size_t len = strlen(parent);
    while (len > 0 && parent[len - 1] == '/') {
        parent[len - 1] = '\0';
        --len;
    }

    char* slash = strrchr(parent, '/');
    if (!slash) return false;
    slash[1] = '\0';
    return directoryExists(parent);
}

static bool sendAll(int fd, const void* data, size_t size) {
    const char* ptr = (const char*)data;
    while (size > 0) {
        ssize_t sent = send(fd, ptr, size, 0);
        if (sent < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (sent == 0) return false;
        ptr += sent;
        size -= (size_t)sent;
    }
    return true;
}

static void formatMdtm(time_t t, char* out, size_t outSize) {
    struct tm* tmv = gmtime(&t);
    if (!tmv) {
        snprintf(out, outSize, "19700101000000");
        return;
    }
    snprintf(out, outSize, "%04d%02d%02d%02d%02d%02d",
             tmv->tm_year + 1900, tmv->tm_mon + 1, tmv->tm_mday,
             tmv->tm_hour, tmv->tm_min, tmv->tm_sec);
}

static void formatUnixListLine(const char* name, const struct stat* st, char* out, size_t outSize) {
    char dateBuf[32] = "Jan 01 00:00";
    struct tm* tmv = localtime(&st->st_mtime);
    if (tmv) {
        strftime(dateBuf, sizeof(dateBuf), "%b %d %H:%M", tmv);
    }

    snprintf(out, outSize,
             "%crw-r--r-- 1 owner group %8ld %s %s\r\n",
             S_ISDIR(st->st_mode) ? 'd' : '-',
             (long)st->st_size,
             dateBuf,
             name);
}

static void formatMlsxLine(const char* ftpPath, const struct stat* st, char* out, size_t outSize) {
    char mdtm[32];
    const char* base = strrchr(ftpPath, '/');
    const char* name = base ? base + 1 : ftpPath;
    if (!name[0]) name = "/";
    formatMdtm(st->st_mtime, mdtm, sizeof(mdtm));
    snprintf(out, outSize,
             "type=%s;size=%ld;modify=%s;perm=adfrw; %s\r\n",
             S_ISDIR(st->st_mode) ? "dir" : "file",
             (long)st->st_size,
             mdtm,
             name);
}

static int acceptPassiveDataConnection(void) {
    if (gPassiveListenFd < 0) return -1;

    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    int dataFd = accept(gPassiveListenFd, (struct sockaddr*)&addr, &len);
    if (dataFd < 0) return -1;
    closePassiveSocket();
    return dataFd;
}

static int openDataConnection(const char* openingReply) {
    if (gDataMode == DATA_MODE_NONE) {
        sendReply(425, "Use PASV, EPSV, PORT, or EPRT first");
        return -1;
    }

    if (openingReply && openingReply[0]) sendReply(150, openingReply);

    if (gDataMode == DATA_MODE_PASSIVE) {
        int fd = acceptPassiveDataConnection();
        if (fd < 0) {
            clearDataMode();
            sendReply(425, "Unable to open passive data connection");
            return -1;
        }
        clearDataMode();
        return fd;
    }

    if (gDataMode == DATA_MODE_ACTIVE) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            clearDataMode();
            sendReply(425, "Unable to create active data socket");
            return -1;
        }
        if (connect(fd, (struct sockaddr*)&gActiveDataAddr, sizeof(gActiveDataAddr)) < 0) {
            close(fd);
            clearDataMode();
            sendReply(425, "Unable to connect active data socket");
            return -1;
        }
        clearDataMode();
        return fd;
    }

    sendReply(425, "No data connection available");
    return -1;
}

static bool openPassiveListener(void) {
    closePassiveSocket();
    gPassiveListenFd = socket(AF_INET, SOCK_STREAM, 0);
    if (gPassiveListenFd < 0) return false;

    int on = 1;
    setsockopt(gPassiveListenFd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = 0;

    if (bind(gPassiveListenFd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        closePassiveSocket();
        return false;
    }
    if (listen(gPassiveListenFd, 1) < 0) {
        closePassiveSocket();
        return false;
    }

    gDataMode = DATA_MODE_PASSIVE;
    memset(&gActiveDataAddr, 0, sizeof(gActiveDataAddr));
    return true;
}

static void replyPassiveInfo(void) {
    struct sockaddr_in pasvAddr;
    struct sockaddr_in ctrlAddr;
    socklen_t pasvLen = sizeof(pasvAddr);
    socklen_t ctrlLen = sizeof(ctrlAddr);
    memset(&pasvAddr, 0, sizeof(pasvAddr));
    memset(&ctrlAddr, 0, sizeof(ctrlAddr));

    if (getsockname(gPassiveListenFd, (struct sockaddr*)&pasvAddr, &pasvLen) < 0) {
        sendReply(425, "Unable to query passive socket");
        return;
    }

    if (getsockname(gControlFd, (struct sockaddr*)&ctrlAddr, &ctrlLen) < 0) {
        sendReply(425, "Unable to query local address");
        return;
    }

    unsigned int host = ntohl(ctrlAddr.sin_addr.s_addr);
    unsigned int p = ntohs(pasvAddr.sin_port);
    char text[128];
    snprintf(text, sizeof(text),
             "Entering Passive Mode (%u,%u,%u,%u,%u,%u)",
             (host >> 24) & 0xFF, (host >> 16) & 0xFF,
             (host >> 8) & 0xFF, host & 0xFF,
             (p >> 8) & 0xFF, p & 0xFF);
    sendReply(227, text);
}

static void replyExtendedPassiveInfo(void) {
    struct sockaddr_in pasvAddr;
    socklen_t pasvLen = sizeof(pasvAddr);
    memset(&pasvAddr, 0, sizeof(pasvAddr));

    if (getsockname(gPassiveListenFd, (struct sockaddr*)&pasvAddr, &pasvLen) < 0) {
        sendReply(425, "Unable to query passive socket");
        return;
    }

    unsigned int p = ntohs(pasvAddr.sin_port);
    char text[128];
    snprintf(text, sizeof(text), "Entering Extended Passive Mode (|||%u|)", p);
    sendReply(229, text);
}

static bool parsePortSpec(const char* arg, struct sockaddr_in* outAddr) {
    unsigned int h1, h2, h3, h4, p1, p2;
    if (sscanf(arg, "%u,%u,%u,%u,%u,%u", &h1, &h2, &h3, &h4, &p1, &p2) != 6) return false;
    if (h1 > 255 || h2 > 255 || h3 > 255 || h4 > 255 || p1 > 255 || p2 > 255) return false;

    memset(outAddr, 0, sizeof(*outAddr));
    outAddr->sin_family = AF_INET;
    outAddr->sin_addr.s_addr = htonl((h1 << 24) | (h2 << 16) | (h3 << 8) | h4);
    outAddr->sin_port = htons((u16)((p1 << 8) | p2));
    return true;
}

static bool parseEprtSpec(const char* arg, struct sockaddr_in* outAddr) {
    if (!arg || !arg[0]) return false;

    char delim = arg[0];
    const char* p = arg + 1;
    const char* afEnd = strchr(p, delim);
    if (!afEnd) return false;
    const char* addr = afEnd + 1;
    const char* addrEnd = strchr(addr, delim);
    if (!addrEnd) return false;
    const char* port = addrEnd + 1;
    const char* portEnd = strchr(port, delim);
    if (!portEnd) return false;

    char afBuf[8];
    char addrBuf[64];
    char portBuf[16];
    size_t afLen = (size_t)(afEnd - p);
    size_t addrLen = (size_t)(addrEnd - addr);
    size_t portLen = (size_t)(portEnd - port);
    if (afLen == 0 || afLen >= sizeof(afBuf) || addrLen == 0 || addrLen >= sizeof(addrBuf) || portLen == 0 || portLen >= sizeof(portBuf)) return false;

    memcpy(afBuf, p, afLen);
    afBuf[afLen] = '\0';
    memcpy(addrBuf, addr, addrLen);
    addrBuf[addrLen] = '\0';
    memcpy(portBuf, port, portLen);
    portBuf[portLen] = '\0';

    if (strcmp(afBuf, "1") != 0) return false;

    memset(outAddr, 0, sizeof(*outAddr));
    outAddr->sin_family = AF_INET;
    unsigned long ip = inet_addr(addrBuf);
    if (ip == INADDR_NONE && strcmp(addrBuf, "255.255.255.255") != 0) return false;
    outAddr->sin_addr.s_addr = ip;

    char* endPtr = NULL;
    long portVal = strtol(portBuf, &endPtr, 10);
    if (!endPtr || *endPtr != '\0' || portVal < 1 || portVal > 65535) return false;
    outAddr->sin_port = htons((u16)portVal);
    return true;
}

static void sendDirectoryListing(const char* ftpPath, bool namesOnly, bool mlsdStyle) {
    char fsPath[FTP_MAX_PATH];
    buildFsPath(ftpPath, fsPath, sizeof(fsPath));

    DIR* dir = opendir(fsPath);
    if (!dir) {
        sendReply(550, "Unable to open directory");
        return;
    }

    int dataFd = openDataConnection(mlsdStyle ? "Opening MLSD data connection" : (namesOnly ? "Opening NLST data connection" : "Opening LIST data connection"));
    if (dataFd < 0) {
        closedir(dir);
        return;
    }

    struct dirent* ent;
    char line[FTP_LINE_MAX];
    bool ok = true;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;

        if (namesOnly) {
            snprintf(line, sizeof(line), "%s\r\n", ent->d_name);
        } else {
            char childFtp[FTP_MAX_PATH];
            char childFs[FTP_MAX_PATH];
            struct stat st;
            if (strcmp(ftpPath, "/") == 0) snprintf(childFtp, sizeof(childFtp), "/%s", ent->d_name);
            else snprintf(childFtp, sizeof(childFtp), "%s/%s", ftpPath, ent->d_name);
            buildFsPath(childFtp, childFs, sizeof(childFs));
            memset(&st, 0, sizeof(st));
            if (stat(childFs, &st) != 0) continue;

            if (mlsdStyle) formatMlsxLine(childFtp, &st, line, sizeof(line));
            else formatUnixListLine(ent->d_name, &st, line, sizeof(line));
        }

        if (!sendAll(dataFd, line, strlen(line))) {
            ok = false;
            break;
        }
    }

    closedir(dir);
    close(dataFd);
    sendReply(ok ? 226 : 426, ok ? "Directory transfer complete" : "Directory transfer aborted");
}

static void sendSinglePathInfo(const char* ftpPath) {
    char fsPath[FTP_MAX_PATH];
    struct stat st;
    buildFsPath(ftpPath, fsPath, sizeof(fsPath));

    if (stat(fsPath, &st) != 0) {
        sendReply(550, "Path not found");
        return;
    }

    char mdtm[32];
    char text[FTP_LINE_MAX];
    formatMdtm(st.st_mtime, mdtm, sizeof(mdtm));
    snprintf(text, sizeof(text),
             "250-Listing\r\n type=%s;size=%ld;modify=%s;perm=adfrw; %s\r\n250 End\r\n",
             S_ISDIR(st.st_mode) ? "dir" : "file",
             (long)st.st_size,
             mdtm,
             ftpPath);
    sendReplyRaw(text);
}

static void sendFileToClient(const char* ftpPath) {
    char fsPath[FTP_MAX_PATH];
    buildFsPath(ftpPath, fsPath, sizeof(fsPath));

    FILE* fp = fopen(fsPath, "rb");
    if (!fp) {
        sendReply(550, "Unable to open file");
        return;
    }

    if (gRestartOffset > 0 && fseek(fp, gRestartOffset, SEEK_SET) != 0) {
        fclose(fp);
        gRestartOffset = 0;
        sendReply(551, "Restart position invalid");
        return;
    }

    int dataFd = openDataConnection("Opening binary mode data connection");
    if (dataFd < 0) {
        fclose(fp);
        return;
    }

    char buffer[FTP_IO_BUF];
    size_t got;
    bool ok = true;
    while ((got = fread(buffer, 1, sizeof(buffer), fp)) > 0) {
        if (!sendAll(dataFd, buffer, got)) {
            ok = false;
            break;
        }
    }
    if (ferror(fp)) ok = false;

    fclose(fp);
    close(dataFd);
    gRestartOffset = 0;
    sendReply(ok ? 226 : 426, ok ? "Transfer complete" : "Transfer aborted");
}

static void receiveFileFromClient(const char* ftpPath, bool append) {
    char fsPath[FTP_MAX_PATH];
    buildFsPath(ftpPath, fsPath, sizeof(fsPath));

    if (!append && !parentDirectoryExists(fsPath)) {
        gRestartOffset = 0;
        sendReply(550, "Parent directory not found");
        return;
    }

    const char* mode = append ? "ab" : (gRestartOffset > 0 ? "r+b" : "wb");
    FILE* fp = fopen(fsPath, mode);
    if (!fp && gRestartOffset > 0) {
        mode = "wb";
        fp = fopen(fsPath, mode);
    }
    if (!fp) {
        gRestartOffset = 0;
        sendReply(550, "Unable to create file");
        return;
    }

    if (append) {
        if (fseek(fp, 0, SEEK_END) != 0) {
            fclose(fp);
            sendReply(550, "Unable to append file");
            return;
        }
    } else if (gRestartOffset > 0) {
        if (fseek(fp, gRestartOffset, SEEK_SET) != 0) {
            fclose(fp);
            gRestartOffset = 0;
            sendReply(551, "Restart position invalid");
            return;
        }
    }

    int dataFd = openDataConnection(append ? "Opening binary mode data connection for append" : "Opening binary mode data connection for upload");
    if (dataFd < 0) {
        fclose(fp);
        return;
    }

    char buffer[FTP_IO_BUF];
    bool ok = true;
    while (1) {
        ssize_t got = recv(dataFd, buffer, sizeof(buffer), 0);
        if (got == 0) break;
        if (got < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (fwrite(buffer, 1, (size_t)got, fp) != (size_t)got) {
            ok = false;
            break;
        }
    }

    fclose(fp);
    close(dataFd);
    gRestartOffset = 0;
    sendReply(ok ? 226 : 426, ok ? "Upload complete" : "Upload aborted");
}

static void handleStatCommand(const char* arg) {
    if (!arg || !arg[0]) {
        char text[FTP_LINE_MAX * 2];
        snprintf(text, sizeof(text),
                 "211-Status\r\n Connected: %s\r\n Current directory: %s\r\n Data mode: %s\r\n211 End\r\n",
                 gClientLine,
                 gWorkingPath,
                 gDataMode == DATA_MODE_PASSIVE ? "PASV/EPSV" : (gDataMode == DATA_MODE_ACTIVE ? "PORT/EPRT" : "None"));
        sendReplyRaw(text);
        return;
    }

    char ftpPath[FTP_MAX_PATH];
    normalizeFtpPath(arg, ftpPath, sizeof(ftpPath));
    sendSinglePathInfo(ftpPath);
}

static void handleHelp(void) {
    sendReplyRaw(
        "214-The following commands are recognized\r\n"
        " USER PASS SYST FEAT PWD XPWD CWD CDUP TYPE MODE STRU OPTS\r\n"
        " PASV EPSV PORT EPRT LIST NLST MLSD MLST STAT\r\n"
        " RETR STOR APPE DELE MKD RMD RNFR RNTO SIZE MDTM REST\r\n"
        " NOOP QUIT ABOR ALLO HELP SITE AUTH PBSZ PROT\r\n"
        "214 Help OK\r\n");
}

static void handleCommand(const char* cmdLine) {
    char cmd[8] = {0};
    char arg[FTP_MAX_PATH] = {0};

    const char* space = strchr(cmdLine, ' ');
    if (space) {
        size_t cmdLen = (size_t)(space - cmdLine);
        if (cmdLen >= sizeof(cmd)) cmdLen = sizeof(cmd) - 1;
        memcpy(cmd, cmdLine, cmdLen);
        while (*space == ' ') ++space;
        snprintf(arg, sizeof(arg), "%s", space);
    } else {
        snprintf(cmd, sizeof(cmd), "%s", cmdLine);
    }

    for (size_t i = 0; cmd[i]; ++i) {
        if (cmd[i] >= 'a' && cmd[i] <= 'z') cmd[i] -= 32;
    }

    char ftpPath[FTP_MAX_PATH];
    char fsPath[FTP_MAX_PATH];
    struct stat st;

    if (strcmp(cmd, "USER") == 0) {
        sendReply(331, "Anonymous login ok, send any password");
    } else if (strcmp(cmd, "PASS") == 0) {
        gLoggedIn = true;
        sendReply(230, "Login successful");
    } else if (strcmp(cmd, "SYST") == 0) {
        sendReply(215, "UNIX Type: L8");
    } else if (strcmp(cmd, "FEAT") == 0) {
        sendReplyRaw(
            "211-Features\r\n"
            " UTF8\r\n"
            " PASV\r\n"
            " EPSV\r\n"
            " PORT\r\n"
            " EPRT\r\n"
            " SIZE\r\n"
            " MDTM\r\n"
            " REST STREAM\r\n"
            " MLST type*;size*;modify*;perm*;\r\n"
            " MLSD\r\n"
            "211 End\r\n");
    } else if (!gLoggedIn && strcmp(cmd, "AUTH") != 0 && strcmp(cmd, "PBSZ") != 0 && strcmp(cmd, "PROT") != 0 && strcmp(cmd, "QUIT") != 0) {
        sendReply(530, "Please login with USER and PASS");
    } else if (strcmp(cmd, "PWD") == 0 || strcmp(cmd, "XPWD") == 0) {
        char text[FTP_LINE_MAX];
        snprintf(text, sizeof(text), "\"%s\" is the current directory", gWorkingPath);
        sendReply(257, text);
    } else if (strcmp(cmd, "TYPE") == 0) {
        if (strcasecmp(arg, "A") == 0 || strcasecmp(arg, "I") == 0 || strcasecmp(arg, "L 8") == 0 || strcasecmp(arg, "L8") == 0) {
            sendReply(200, "Type set");
        } else {
            sendReply(504, "Type not supported");
        }
    } else if (strcmp(cmd, "MODE") == 0) {
        if (strcasecmp(arg, "S") == 0 || !arg[0]) sendReply(200, "Mode set to Stream");
        else sendReply(504, "Only stream mode supported");
    } else if (strcmp(cmd, "STRU") == 0) {
        if (strcasecmp(arg, "F") == 0 || !arg[0]) sendReply(200, "Structure set to File");
        else sendReply(504, "Only file structure supported");
    } else if (strcmp(cmd, "OPTS") == 0) {
        if (strncasecmp(arg, "UTF8", 4) == 0) sendReply(200, "UTF8 enabled");
        else if (strncasecmp(arg, "MLST", 4) == 0) sendReply(200, "MLST options accepted");
        else sendReply(200, "Options ok");
    } else if (strcmp(cmd, "CLNT") == 0) {
        sendReply(200, "Client name noted");
    } else if (strcmp(cmd, "PBSZ") == 0) {
        sendReply(200, "PBSZ=0");
    } else if (strcmp(cmd, "PROT") == 0) {
        sendReply(200, "Protection set to Clear");
    } else if (strcmp(cmd, "AUTH") == 0) {
        sendReply(502, "AUTH TLS not supported");
    } else if (strcmp(cmd, "NOOP") == 0) {
        sendReply(200, "NOOP ok");
    } else if (strcmp(cmd, "ALLO") == 0) {
        sendReply(202, "ALLO command ignored");
    } else if (strcmp(cmd, "ABOR") == 0) {
        clearDataMode();
        gRestartOffset = 0;
        sendReply(226, "Abort successful");
    } else if (strcmp(cmd, "QUIT") == 0) {
        sendReply(221, "Goodbye");
        gWantClose = true;
    } else if (strcmp(cmd, "HELP") == 0 || strcmp(cmd, "SITE HELP") == 0) {
        handleHelp();
    } else if (strcmp(cmd, "STAT") == 0) {
        handleStatCommand(arg);
    } else if (strcmp(cmd, "SITE") == 0) {
        sendReply(200, "SITE command ok");
    } else if (strcmp(cmd, "PASV") == 0) {
        clearDataMode();
        if (!openPassiveListener()) sendReply(425, "Cannot enter passive mode");
        else replyPassiveInfo();
    } else if (strcmp(cmd, "EPSV") == 0) {
        clearDataMode();
        if (!openPassiveListener()) sendReply(425, "Cannot enter passive mode");
        else replyExtendedPassiveInfo();
    } else if (strcmp(cmd, "PORT") == 0) {
        struct sockaddr_in addr;
        if (!parsePortSpec(arg, &addr)) sendReply(501, "Invalid PORT syntax");
        else {
            clearDataMode();
            gActiveDataAddr = addr;
            gDataMode = DATA_MODE_ACTIVE;
            sendReply(200, "PORT command successful");
        }
    } else if (strcmp(cmd, "EPRT") == 0) {
        struct sockaddr_in addr;
        if (!parseEprtSpec(arg, &addr)) sendReply(522, "Network protocol not supported");
        else {
            clearDataMode();
            gActiveDataAddr = addr;
            gDataMode = DATA_MODE_ACTIVE;
            sendReply(200, "EPRT command successful");
        }
    } else if (strcmp(cmd, "CWD") == 0) {
        normalizeFtpPath(arg, ftpPath, sizeof(ftpPath));
        buildFsPath(ftpPath, fsPath, sizeof(fsPath));
        if (!directoryExists(fsPath)) sendReply(550, "Directory not found");
        else {
            snprintf(gWorkingPath, sizeof(gWorkingPath), "%s", ftpPath);
            sendReply(250, "Directory changed");
        }
    } else if (strcmp(cmd, "CDUP") == 0) {
        normalizeFtpPath("..", ftpPath, sizeof(ftpPath));
        snprintf(gWorkingPath, sizeof(gWorkingPath), "%s", ftpPath);
        sendReply(200, "Directory changed");
    } else if (strcmp(cmd, "LIST") == 0) {
        const char* pathArg = skipListOptions(arg);
        if (pathArg[0]) normalizeFtpPath(pathArg, ftpPath, sizeof(ftpPath));
        else snprintf(ftpPath, sizeof(ftpPath), "%s", gWorkingPath);
        sendDirectoryListing(ftpPath, false, false);
    } else if (strcmp(cmd, "NLST") == 0) {
        const char* pathArg = skipListOptions(arg);
        if (pathArg[0]) normalizeFtpPath(pathArg, ftpPath, sizeof(ftpPath));
        else snprintf(ftpPath, sizeof(ftpPath), "%s", gWorkingPath);
        sendDirectoryListing(ftpPath, true, false);
    } else if (strcmp(cmd, "MLSD") == 0) {
        const char* pathArg = skipListOptions(arg);
        if (pathArg[0]) normalizeFtpPath(pathArg, ftpPath, sizeof(ftpPath));
        else snprintf(ftpPath, sizeof(ftpPath), "%s", gWorkingPath);
        sendDirectoryListing(ftpPath, false, true);
    } else if (strcmp(cmd, "MLST") == 0) {
        const char* pathArg = arg[0] ? arg : gWorkingPath;
        normalizeFtpPath(pathArg, ftpPath, sizeof(ftpPath));
        sendSinglePathInfo(ftpPath);
    } else if (strcmp(cmd, "RETR") == 0) {
        normalizeFtpPath(arg, ftpPath, sizeof(ftpPath));
        sendFileToClient(ftpPath);
    } else if (strcmp(cmd, "STOR") == 0) {
        normalizeFtpPath(arg, ftpPath, sizeof(ftpPath));
        receiveFileFromClient(ftpPath, false);
    } else if (strcmp(cmd, "APPE") == 0) {
        normalizeFtpPath(arg, ftpPath, sizeof(ftpPath));
        receiveFileFromClient(ftpPath, true);
    } else if (strcmp(cmd, "REST") == 0) {
        char* endPtr = NULL;
        long ofs = strtol(arg, &endPtr, 10);
        if (!arg[0] || !endPtr || *endPtr != '\0' || ofs < 0) sendReply(501, "Invalid restart position");
        else {
            gRestartOffset = ofs;
            sendReply(350, "Restart position accepted");
        }
    } else if (strcmp(cmd, "DELE") == 0) {
        normalizeFtpPath(arg, ftpPath, sizeof(ftpPath));
        buildFsPath(ftpPath, fsPath, sizeof(fsPath));
        if (remove(fsPath) == 0) sendReply(250, "File deleted");
        else sendReply(550, "Delete failed");
    } else if (strcmp(cmd, "MKD") == 0 || strcmp(cmd, "XMKD") == 0) {
        normalizeFtpPath(arg, ftpPath, sizeof(ftpPath));
        buildFsPath(ftpPath, fsPath, sizeof(fsPath));
        if (mkdir(fsPath, 0777) == 0) {
            char text[FTP_LINE_MAX];
            snprintf(text, sizeof(text), "\"%s\" created", ftpPath);
            sendReply(257, text);
        } else sendReply(550, "Create directory failed");
    } else if (strcmp(cmd, "RMD") == 0 || strcmp(cmd, "XRMD") == 0) {
        normalizeFtpPath(arg, ftpPath, sizeof(ftpPath));
        buildFsPath(ftpPath, fsPath, sizeof(fsPath));
        if (rmdir(fsPath) == 0) sendReply(250, "Directory removed");
        else sendReply(550, "Remove directory failed");
    } else if (strcmp(cmd, "RNFR") == 0) {
        normalizeFtpPath(arg, ftpPath, sizeof(ftpPath));
        buildFsPath(ftpPath, fsPath, sizeof(fsPath));
        if (!fileExists(fsPath)) sendReply(550, "Source not found");
        else {
            snprintf(gRenameFrom, sizeof(gRenameFrom), "%s", fsPath);
            gHaveRenameFrom = true;
            sendReply(350, "Ready for RNTO");
        }
    } else if (strcmp(cmd, "RNTO") == 0) {
        if (!gHaveRenameFrom) sendReply(503, "Send RNFR first");
        else {
            normalizeFtpPath(arg, ftpPath, sizeof(ftpPath));
            buildFsPath(ftpPath, fsPath, sizeof(fsPath));
            if (rename(gRenameFrom, fsPath) == 0) sendReply(250, "Rename successful");
            else sendReply(550, "Rename failed");
            gHaveRenameFrom = false;
        }
    } else if (strcmp(cmd, "SIZE") == 0) {
        normalizeFtpPath(arg, ftpPath, sizeof(ftpPath));
        buildFsPath(ftpPath, fsPath, sizeof(fsPath));
        if (stat(fsPath, &st) == 0 && S_ISREG(st.st_mode)) {
            char text[64];
            snprintf(text, sizeof(text), "%ld", (long)st.st_size);
            sendReply(213, text);
        } else sendReply(550, "File not found");
    } else if (strcmp(cmd, "MDTM") == 0) {
        normalizeFtpPath(arg, ftpPath, sizeof(ftpPath));
        buildFsPath(ftpPath, fsPath, sizeof(fsPath));
        if (stat(fsPath, &st) == 0) {
            char text[32];
            formatMdtm(st.st_mtime, text, sizeof(text));
            sendReply(213, text);
        } else sendReply(550, "File not found");
    } else {
        sendReply(502, "Command not implemented");
    }
}

bool ftpServerInit(int control_port, const char* root_path) {
    snprintf(gRootPath, sizeof(gRootPath), "%s", root_path ? root_path : "fat:/");
    size_t rootLen = strlen(gRootPath);
    if (rootLen == 0) {
        snprintf(gRootPath, sizeof(gRootPath), "fat:/");
    } else if (gRootPath[rootLen - 1] != '/' && rootLen + 1 < sizeof(gRootPath)) {
        gRootPath[rootLen] = '/';
        gRootPath[rootLen + 1] = '\0';
    }
    snprintf(gWorkingPath, sizeof(gWorkingPath), "/");
    snprintf(gClientLine, sizeof(gClientLine), "No client");
    gRestartOffset = 0;
    clearDataMode();

    gListenFd = socket(AF_INET, SOCK_STREAM, 0);
    if (gListenFd < 0) {
        ftpStatus("socket() failed");
        return false;
    }

    int on = 1;
    setsockopt(gListenFd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((u16)control_port);

    if (bind(gListenFd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        closeFd(&gListenFd);
        ftpStatus("bind() failed");
        return false;
    }
    if (listen(gListenFd, 1) < 0) {
        closeFd(&gListenFd);
        ftpStatus("listen() failed");
        return false;
    }

    setNonBlocking(gListenFd);
    resetClientState();
    ftpStatus("Listening on port 21");
    return true;
}

static void tryAcceptClient(void) {
    if (gListenFd < 0 || gControlFd >= 0) return;

    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    int fd = accept(gListenFd, (struct sockaddr*)&addr, &len);
    if (fd < 0) return;

    gControlFd = fd;
    setNonBlocking(gControlFd);
    snprintf(gClientLine, sizeof(gClientLine), "%s", inet_ntoa(addr.sin_addr));
    ftpStatus("Client connected");
    gSessionCount++;
    sendReply(220, "Nintendo DSi FTP server ready");
}

static void processControlSocket(void) {
    if (gControlFd < 0) return;

    char temp[128];
    ssize_t got = recv(gControlFd, temp, sizeof(temp), 0);
    if (got == 0) {
        resetClientState();
        return;
    }
    if (got < 0) return;

    for (ssize_t i = 0; i < got; ++i) {
        char c = temp[i];
        if (c == '\r') continue;
        if (c == '\n') {
            gRecvLine[gRecvLen] = '\0';
            if (gRecvLen > 0) handleCommand(gRecvLine);
            gRecvLen = 0;
        } else if (gRecvLen < FTP_LINE_MAX - 1) {
            gRecvLine[gRecvLen++] = c;
        }
    }

    if (gWantClose) resetClientState();
}

void ftpServerPoll(void) {
    tryAcceptClient();
    processControlSocket();
}

void ftpServerShutdown(void) {
    resetClientState();
    closeFd(&gListenFd);
}

const char* ftpServerGetStatusLine(void) {
    return gStatusLine;
}

const char* ftpServerGetClientLine(void) {
    return gClientLine;
}

unsigned int ftpServerGetSessionCount(void) {
    return gSessionCount;
}

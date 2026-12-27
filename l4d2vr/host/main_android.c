/* Quest entry: NativeActivity (no Java). android_main keeps the Android event loop going; the
 * game runs l4d2_main (main.c) on its own thread.
 *  - Base game: /sdcard/L4D2VR (copied from the PC by tools\push-quest.ps1; no mod files).
 *  - Steam mods: /sdcard/L4D2VR/left4dead2/addons/*.vpk (util.c host_mods_init). The folders are made at the
 *    first start, also when there is no game yet (first_start).
 *  - The mod (L4D2VR 1.1.8: d3d9.dll, vr/, left4dead2/ files, the 32-bit runtime DLLs) is in the
 *    APK's assets under port/ and unpacked to <app files>/port when the APK changes (the list is
 *    assets/port-files.txt, made by tools\build-quest.ps1: AAssetDir lists no folders).
 *  - Saves, cfg and logs: <app external files>/User (L4D2_USER_DIR).
 *  - Log: stderr/stdout go to logcat (tag "l4d2vr") and <app external files>/log.txt.
 *  - Settings for tests: <app external files>/env.txt, KEY=VALUE lines (L4D2_ARGS, L4D2_VR_HZ, ...). */
#define _GNU_SOURCE
#include <android_native_app_glue.h>
#include <android/asset_manager.h>
#include <android/log.h>
#include <errno.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <jni.h>
#include <net/if.h>
#include <strings.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/syscall.h>

#define GAME_DIR "/sdcard/L4D2VR"
int l4d2_main(int argc, char **argv);
struct android_app *g_app;

static FILE *logf_;
static void *log_pump(void *p) {
    int fd = (int)(intptr_t)p; char buf[4096]; size_t have = 0;
    for (;;) {
        ssize_t n = read(fd, buf + have, sizeof buf - 1 - have);
        if (n <= 0) break;
        have += (size_t)n; buf[have] = 0;
        char *s = buf, *nl;
        while ((nl = strchr(s, '\n'))) {
            *nl = 0;
            __android_log_write(ANDROID_LOG_INFO, "l4d2vr", s);
            if (logf_) { fputs(s, logf_); fputc('\n', logf_); fflush(logf_); }
            s = nl + 1;
        }
        have = strlen(s); memmove(buf, s, have);
        if (have == sizeof buf - 1) { __android_log_write(ANDROID_LOG_INFO, "l4d2vr", buf); have = 0; }
    }
    return 0;
}
static void log_start(const char *dir) {
    char p[512]; snprintf(p, sizeof p, "%s/log.txt", dir ? dir : "/sdcard");
    logf_ = fopen(p, "w");
    int fds[2]; if (pipe(fds)) return;
    dup2(fds[1], 2); dup2(fds[1], 1);
    setvbuf(stderr, 0, _IONBF, 0); setvbuf(stdout, 0, _IOLBF, 0);
    pthread_t t; pthread_create(&t, 0, log_pump, (void *)(intptr_t)fds[0]); pthread_detach(t);
}

static void mkdirs(const char *path) {
    char p[1024]; snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(p, 0775); *s = '/'; }
    mkdir(p, 0775);
}
static char *asset_text(AAssetManager *am, const char *name, size_t *len) {
    AAsset *a = AAssetManager_open(am, name, AASSET_MODE_BUFFER);
    if (!a) return NULL;
    size_t n = (size_t)AAsset_getLength(a);
    char *t = malloc(n + 1);
    if (t) { memcpy(t, AAsset_getBuffer(a), n); t[n] = 0; }
    AAsset_close(a);
    if (len) *len = n;
    return t;
}
/* unpacks assets/port/... into dir when assets/port-files.txt differs from the copy kept there */
static int unpack_port(AAssetManager *am, const char *dir) {
    size_t ln; char *list = asset_text(am, "port-files.txt", &ln);
    if (!list) { fprintf(stderr, "the APK has no port files (assets/port-files.txt)\n"); return 0; }
    char marker[1024]; snprintf(marker, sizeof marker, "%s/port-files.txt", dir);
    FILE *m = fopen(marker, "rb");
    if (m) {
        char *old = malloc(ln + 2); size_t on = fread(old, 1, ln + 1, m); fclose(m);
        int same = on == ln && !memcmp(old, list, ln);
        free(old);
        if (same) { free(list); return 1; }
    }
    fprintf(stderr, "unpacking the mod files to %s\n", dir);
    mkdirs(dir);
    unsigned files = 0, failed = 0; unsigned long long bytes = 0;
    char *save = NULL;
    for (char *line = strtok_r(list, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        /* skip only a '..' folder step (names like helicopter_army_trophy..vtf are real) */
        if (!*line || line[0] == '/' || !strncmp(line, "../", 3) || strstr(line, "/../") ||
            (strlen(line) >= 3 && !strcmp(line + strlen(line) - 3, "/.."))) continue;
        char an[1024], out[1024]; snprintf(an, sizeof an, "port/%s", line); snprintf(out, sizeof out, "%s/%s", dir, line);
        char *slash = strrchr(out, '/'); if (slash) { *slash = 0; mkdirs(out); *slash = '/'; }
        AAsset *a = AAssetManager_open(am, an, AASSET_MODE_STREAMING);
        if (!a) { fprintf(stderr, "  missing asset %s\n", an); failed++; continue; }
        FILE *f = fopen(out, "wb");
        if (!f) { fprintf(stderr, "  cannot write %s (%d)\n", out, errno); AAsset_close(a); failed++; continue; }
        char buf[1 << 16]; int n;
        while ((n = AAsset_read(a, buf, sizeof buf)) > 0) { fwrite(buf, 1, (size_t)n, f); bytes += (unsigned)n; }
        fclose(f); AAsset_close(a); files++;
    }
    free(list);
    /* the marker last and only when every file is there: an interrupted or failed unpack runs
     * again next time (first headset run: all assets missing, marker written, never retried) */
    if (!failed) {
        list = asset_text(am, "port-files.txt", &ln);
        if ((m = fopen(marker, "wb"))) { fwrite(list, 1, ln, m); fclose(m); }
        free(list);
    } else { remove(marker); fprintf(stderr, "%u mod files failed to unpack\n", failed); }
    fprintf(stderr, "unpacked %u files, %.1f MB\n", files, bytes / 1048576.0);
    return 1;
}

#ifdef L4D2_PGO_GEN
extern int __llvm_profile_write_file(void);
static void *pgo_dump(void *p) {
    for (int n = 1; ; n++) {
        sleep(60);
        int r = __llvm_profile_write_file();
        fprintf(stderr, "pgo: profile written to %s (%d), minute %d\n", (const char *)p, r, n);
    }
    return 0;
}
#endif
/* ---- first start ----
 * /sdcard/L4D2VR (the copied game) and its left4dead2/addons (Steam mods) are made even when there
 * is no game yet, so the user only has to fill them from the PC. That needs "All files access": asked
 * for once through the system's settings page. */
#define MODS_DIR GAME_DIR "/left4dead2/addons"
#define MP_FILE GAME_DIR "/multiplayer.txt"
#define PIC_FILE GAME_DIR "/picture.txt"
#define MP_ADDR GAME_DIR "/my address.txt"
static volatile int resumed_count;
static JNIEnv *jni(void) {
    JNIEnv *e = 0; JavaVM *vm = g_app->activity->vm;
    if ((*vm)->GetEnv(vm, (void **)&e, JNI_VERSION_1_6) != JNI_OK && (*vm)->AttachCurrentThread(vm, &e, 0) != JNI_OK) return 0;
    return e;
}
static int jfail(JNIEnv *e) { if (!(*e)->ExceptionCheck(e)) return 0; (*e)->ExceptionDescribe(e); (*e)->ExceptionClear(e); return 1; }
static int files_allowed(JNIEnv *e) {
    jclass c = (*e)->FindClass(e, "android/os/Environment"); if (jfail(e) || !c) return 1;
    jmethodID m = (*e)->GetStaticMethodID(e, c, "isExternalStorageManager", "()Z"); if (jfail(e) || !m) return 1;   /* Android 10: legacy storage */
    int r = (*e)->CallStaticBooleanMethod(e, c, m); return jfail(e) ? 1 : r;
}
static int ask_files(JNIEnv *e, const char *action, int with_package) {
    jclass ic = (*e)->FindClass(e, "android/content/Intent"); if (jfail(e)) return 0;
    jobject in = (*e)->NewObject(e, ic, (*e)->GetMethodID(e, ic, "<init>", "(Ljava/lang/String;)V"), (*e)->NewStringUTF(e, action));
    if (jfail(e)) return 0;
    if (with_package) {
        jclass uc = (*e)->FindClass(e, "android/net/Uri");
        jobject u = (*e)->CallStaticObjectMethod(e, uc, (*e)->GetStaticMethodID(e, uc, "parse", "(Ljava/lang/String;)Landroid/net/Uri;"),
                                                 (*e)->NewStringUTF(e, "package:com.l4d2vrport.left4dead2vr"));
        (*e)->CallObjectMethod(e, in, (*e)->GetMethodID(e, ic, "setData", "(Landroid/net/Uri;)Landroid/content/Intent;"), u);
        if (jfail(e)) return 0;
    }
    jobject act = g_app->activity->clazz; jclass ac = (*e)->GetObjectClass(e, act);
    (*e)->CallVoidMethod(e, act, (*e)->GetMethodID(e, ac, "startActivity", "(Landroid/content/Intent;)V"), in);
    return !jfail(e);
}
/* new files show up on a PC over USB only once the media index knows them */
static void index_for_usb(JNIEnv *e, const char *const *paths, int n) {
    jclass mc = (*e)->FindClass(e, "android/media/MediaScannerConnection"); if (jfail(e)) return;
    jobjectArray a = (*e)->NewObjectArray(e, n, (*e)->FindClass(e, "java/lang/String"), 0);
    for (int i = 0; i < n; i++) (*e)->SetObjectArrayElement(e, a, i, (*e)->NewStringUTF(e, paths[i]));
    (*e)->CallStaticVoidMethod(e, mc, (*e)->GetStaticMethodID(e, mc, "scanFile",
        "(Landroid/content/Context;[Ljava/lang/String;[Ljava/lang/String;Landroid/media/MediaScannerConnection$OnScanCompletedListener;)V"),
        g_app->activity->clazz, a, (jobject)0, (jobject)0);
    jfail(e);
}
static int make_folders(JNIEnv *e) {
    static const char *const readme[] = { GAME_DIR "/readme.txt", MODS_DIR "/how to add mods.txt", MP_FILE, PIC_FILE };
    static const char *const text[] = {
        "Left 4 Dead 2 VR\r\n\r\nCopy everything from your PC's Steam folder\r\n  steamapps\\common\\Left 4 Dead 2\r\n"
        "into this folder (left4dead2.exe ends up next to this file), then start the app again.\r\n"
        "Steam mods (.vpk files) go into left4dead2\\addons.\r\n",
        "Steam mods for Left 4 Dead 2 VR\r\n\r\nPut .vpk files here. On your PC, Steam Workshop mods are in\r\n"
        "  steamapps\\common\\Left 4 Dead 2\\left4dead2\\addons\\workshop\r\n"
        "New mods are turned on at the next start. Turn them off or on in the game: Extras > Add-ons.\r\n",
        "# Left 4 Dead 2 VR multiplayer. Lines that start with # are ignored.\r\n"
        "# Write ONE of these below, save, and start the game again:\r\n"
        "#   alone                      normal game (main menu)\r\n"
        "#   host                       host a game that others on your network can join\r\n"
        "#   host c2m1_highway          the same, on another map\r\n"
        "#   join 192.168.1.20          join a server at this address (add :port if it is not 27015)\r\n"
        "# When you host, \"my address.txt\" next to this file says what the others join.\r\n"
        "# The server must not check Steam accounts (sv_lan 1). No Steam invites or official servers.\r\n"
        "\r\nalone\r\n\r\n# The name other players see:\r\nname Survivor\r\n",
        "# Left 4 Dead 2 VR picture. Lines that start with # are ignored.\r\n"
        "# Write ONE of these below, save, and start the game again:\r\n"
        "#   fast       a slightly smaller picture that the headset sharpens: more frames per second\r\n"
        "#   full       full size, slower\r\n"
        "#   lite       a smaller picture with smoothed edges and less texture filtering: the most frames per second\r\n"
        "# And, if you like, on a line of its own:\r\n"
        "#   edges      smoothed edges with fast or full\r\n"
        "# The game's shader and effect detail is medium (more frames per second). For high, a line of its own:\r\n"
        "#   highgraphics\r\n"
        "# Sharper eye pictures (fewer frames per second in quiet scenes), a line of its own:\r\n"
        "#   sharper\r\n"
        "# Without the extra sharpening of fine detail, a line of its own:\r\n"
        "#   soft\r\n"
        "# The left grip reloads. To reload by hand (grab the magazine) instead, a line of its own:\r\n"
        "#   handreload\r\n"
        "# And, if you like, this one on a line of its own (being tried out):\r\n"
        "#   smooth     72 pictures a second: the game fills in pictures between its own\r\n"
        "# The game draws on a second processor core (more frames per second). To turn that off, a line of its own:\r\n"
        "#   onethread  everything on one core, as before\r\n"
        "# The game's zombie/AI work also runs on its own core (faster hordes). To turn that off, a line of its own:\r\n"
        "#   nohostthread\r\n"
        "# Being tried out: the game held at 36 pictures a second and the headset makes every second picture (SpaceWarp):\r\n"
        "#   spacewarp\r\n"
        "# The same with smaller (softer) eye pictures, so quiet scenes really hold 36 (hordes stay ~26, the processor is the limit):\r\n"
        "#   spacewarp36\r\n"
        "\r\nlite\r\n" };
    mkdirs(MODS_DIR);
    if (access(MODS_DIR, W_OK)) { fprintf(stderr, "cannot make %s (%s)\n", MODS_DIR, strerror(errno)); return 0; }
    int made = 0;
    for (int i = 0; i < 4; i++) if (access(readme[i], F_OK)) { FILE *f = fopen(readme[i], "wb"); if (f) { fputs(text[i], f); fclose(f); made = 1; } }
    if (made) { fprintf(stderr, "made %s and %s\n", GAME_DIR, MODS_DIR); if (e) index_for_usb(e, readme, 4); }
    return 1;
}
static int game_there(void) { return !access(GAME_DIR "/left4dead2.exe", R_OK) && !access(GAME_DIR "/left4dead2/pak01_dir.vpk", R_OK); }
void vrb_setup_screen(void);                  /* vr_xr_android.c: shows assets/setup.rgba, never ends */
static void first_start(void) {
    JNIEnv *e = jni();
    if (e && !files_allowed(e)) {
        fprintf(stderr, "no \"All files access\" yet: asking for it\n");
        for (int i = 0; i < 50 && !resumed_count; i++) usleep(100000);
        int seen = resumed_count;
        if (!ask_files(e, "android.settings.MANAGE_APP_ALL_FILES_ACCESS_PERMISSION", 1)) ask_files(e, "android.settings.MANAGE_ALL_FILES_ACCESS_PERMISSION", 0);
        /* until it is given, or the user comes back without giving it */
        while (!files_allowed(e) && resumed_count == seen) usleep(300000);
        for (int i = 0; i < 10 && !files_allowed(e); i++) usleep(200000);
        fprintf(stderr, "All files access: %s\n", files_allowed(e) ? "given" : "not given");
    }
    make_folders(e);
    if (!game_there() || getenv("L4D2_SETUP_TEST")) {
        fprintf(stderr, "no game in %s: showing what to copy\n", GAME_DIR);
        vrb_setup_screen();
        for (;;) sleep(60);
    }
}
/* ---- multiplayer.txt: "host [map]", "join <address[:port]>" or "alone", and "name <name>" ----
 * Turned into the game's own command line. The words end up in that command line, so only characters that
 * maps and addresses are made of are taken. L4D2_ARGS in env.txt (tests) wins over host and join. */
static int only(const char *s, const char *extra) {
    if (!*s) return 0;
    for (; *s; s++) if (!(*s >= 'a' && *s <= 'z') && !(*s >= 'A' && *s <= 'Z') && !(*s >= '0' && *s <= '9') && !strchr(extra, *s)) return 0;
    return 1;
}
static void write_address(void) {
    struct ifaddrs *list = 0; char ip[64] = "";
    if (getifaddrs(&list)) return;
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || (i->ifa_flags & IFF_LOOPBACK) || !(i->ifa_flags & IFF_UP)) continue;
        if (!ip[0] || !strncmp(i->ifa_name, "wlan", 4)) inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof ip);
    }
    freeifaddrs(list);
    fprintf(stderr, "multiplayer: this headset is %s\n", ip[0] ? ip : "not on a network");
    if (!ip[0]) return;
    FILE *f = fopen(MP_ADDR, "wb"); if (!f) return;
    fprintf(f, "This headset's address: %s\r\n\r\nOther headset: write   join %s   in its multiplayer.txt\r\nPC: in the game's console type   connect %s\r\n", ip, ip, ip);
    fclose(f);
    JNIEnv *e = jni(); static const char *const p[] = { MP_ADDR }; if (e) index_for_usb(e, p, 1);
}
static void multiplayer(void) {
    FILE *f = fopen(MP_FILE, "rb"); if (!f) return;
    char line[512], args[512] = ""; int host = 0, first = 1;
    while (fgets(line, sizeof line, f)) {
        char *s = line; if (first && !strncmp(s, "\xef\xbb\xbf", 3)) s += 3;   /* Notepad's UTF-8 mark */
        first = 0; s += strspn(s, " \t"); s[strcspn(s, "\r\n")] = 0;
        for (size_t n = strlen(s); n && (s[n - 1] == ' ' || s[n - 1] == '\t'); ) s[--n] = 0;
        if (!*s || *s == '#') continue;
        size_t w = strcspn(s, " \t"); char *v = s + w; v += strspn(v, " \t");
        if (w == 4 && !strncasecmp(s, "name", 4)) {
            char nm[32]; size_t k = 0; for (; *v && k < 31; v++) if ((unsigned char)*v >= 32 && *v != '"' && *v != ';' && *v != '%') nm[k++] = *v;
            while (k && ((unsigned char)nm[k - 1] & 0xC0) == 0x80 && k == 31) k--;
            nm[k] = 0; if (k) setenv("L4D2_STEAM_NAME", nm, 0);
        } else if (w == 4 && !strncasecmp(s, "host", 4)) {
            if (*v && !only(v, "_-")) { fprintf(stderr, "multiplayer: bad map name in \"%s\"\n", s); continue; }
            snprintf(args, sizeof args, "+sv_lan 1 +sv_allow_lobby_connect_only 0 +map %s", *v ? v : "c1m1_hotel"); host = 1;
        } else if (w == 4 && !strncasecmp(s, "join", 4)) {
            if (!only(v, ".:-")) { fprintf(stderr, "multiplayer: bad address in \"%s\"\n", s); continue; }
            snprintf(args, sizeof args, "+connect %s%s", v, strchr(v, ':') ? "" : ":27015"); host = 0;
        } else if (w == 5 && !strncasecmp(s, "alone", 5)) { args[0] = 0; host = 0; }
        else fprintf(stderr, "multiplayer: cannot read the line \"%s\"\n", s);
    }
    fclose(f);
    if (args[0] && getenv("L4D2_ARGS")) { fprintf(stderr, "multiplayer: not used, env.txt has L4D2_ARGS\n"); return; }
    fprintf(stderr, "multiplayer: %s\n", args[0] ? args : "alone");
    if (!args[0]) return;
    setenv("L4D2_ARGS", args, 1);
    if (host) { setenv("L4D2_NET_OPEN", "1", 1); write_address(); }
}
/* ---- picture.txt: "lite" (default), "fast" or "full"; and "smooth" for 72 pictures a second (in-between pictures, vr_steady.inl) ---- (L4D2_EYE_SCALE / L4D2_LAYER in env.txt win) */
/* The game's own graphics level (medium is forced): before the game
 * starts, its video.txt gets shader detail (gpu_level) and effect detail (cpu_level) set to medium. Measured: quiet scene
 * 34.5 -> 44.5 pictures a second. "highgraphics" in picture.txt puts high back (3 and 2, what the game picked itself). */
static void graphics_level(int high) {
    char user[700], out[9000], line[256]; const char *u = getenv("L4D2_USER_DIR");
    snprintf(user, sizeof user, "%s/left4dead2/cfg/video.txt", u ? u : ".");
    FILE *f = fopen(user, "rb");
    if (!f) {
        /* first start: the file the game itself makes on a Quest 2, with the levels set. The PC copy's video.txt is no use here:
         * it names another graphics card, so the game threw it away and went to high (new-install test, 2026-12-22) */
        for (char *p = user + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(user, 0775); *p = '/'; }
        static const char *const kv[][2] = { { "vendorid", "20803" }, { "DeviceID", "100990978" }, { "setting.fullscreen", "0" }, { "setting.nowindowborder", "1" },
            { "setting.aspectratiomode", "1" }, { "setting.mat_vsync", "1" }, { "setting.mat_monitorgamma", "2.200000" }, { "setting.mat_queue_mode", "-1" },
            { "setting.mat_forceaniso", "16" }, { "setting.gpu_level", "3" }, { "setting.cpu_level", "2" }, { "setting.videoconfig_version", "1" }, { "setting.mem_level", "2" },
            { "setting.gpu_mem_level", "0" }, { "setting.mat_triplebuffered", "0" }, { "setting.defaultres", "1280" }, { "setting.defaultresheight", "720" } };
        /* videodefaults.txt too: when it differs from what the game works out for this machine, video.txt is made anew (high) */
        char defs[720]; snprintf(defs, sizeof defs, "%s/left4dead2/cfg/videodefaults.txt", u ? u : ".");
        for (int k = 0; k < 2; k++) {
        f = fopen(k ? user : defs, "wb"); if (!f) { fprintf(stderr, "graphics: cannot write the video settings (%s)\n", strerror(errno)); return; }
        fprintf(f, "\"config\"\r\n{\r\n");
        for (unsigned i = 0; i < sizeof kv / sizeof *kv; i++) fprintf(f, "\t\"%s\"\t\t\"%s\"\r\n", kv[i][0], kv[i][1]);
        fprintf(f, "}\r\n"); fclose(f);
        }
        f = fopen(user, "rb"); if (!f) return;
        fprintf(stderr, "graphics: first start, wrote video.txt\n");
    }
    size_t n = 0;
    while (n + sizeof line < sizeof out && fgets(line, sizeof line, f)) {
        const char *key = strstr(line, "\"setting.gpu_level\"") ? "setting.gpu_level" : strstr(line, "\"setting.cpu_level\"") ? "setting.cpu_level" : 0;
        if (key) n += (size_t)snprintf(out + n, sizeof out - n, "\t\"%s\"\t\t\"%d\"\r\n", key, high ? (key[8] == 'g' ? 3 : 2) : 1);
        else n += (size_t)snprintf(out + n, sizeof out - n, "%s", line);
    }
    int whole = feof(f); fclose(f);
    if (!whole) { fprintf(stderr, "graphics: video.txt too long, left alone\n"); return; }
    for (char *p = user + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(user, 0775); *p = '/'; }
    f = fopen(user, "wb");
    if (!f) { fprintf(stderr, "graphics: cannot write video.txt (%s)\n", strerror(errno)); return; }
    fwrite(out, 1, n, f); fclose(f);
    fprintf(stderr, "graphics: %s\n", high ? "high" : "medium");
}
/* Left grip reloads: the mod keeps that grip for reloading by hand unless its own
 * vr/config.txt says MagazineInteractionEnabled=false. Set at every start; "handreload" in picture.txt puts hand reload back.
 * The other lines of the file stay as they are. */
static void grip_reload(int grip) {
    char path[700], tmp[720], line[1024]; const char *u = getenv("L4D2_USER_DIR");
    snprintf(path, sizeof path, "%s/vr/config.txt", u ? u : ".");
    for (char *p = path + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(path, 0775); *p = '/'; }
    snprintf(tmp, sizeof tmp, "%s.new", path);
    FILE *in = fopen(path, "rb"), *out = fopen(tmp, "wb");
    if (!out) { if (in) fclose(in); fprintf(stderr, "reload: cannot write vr/config.txt (%s)\n", strerror(errno)); return; }
    int found = 0, nl = 1;
    while (in && fgets(line, sizeof line, in)) {
        if (nl && !strncmp(line, "MagazineInteractionEnabled=", 27)) { snprintf(line, sizeof line, "MagazineInteractionEnabled=%s\r\n", grip ? "false" : "true"); found = 1; }
        fputs(line, out); nl = strchr(line, '\n') != 0;
    }
    if (!found) fprintf(out, "%sMagazineInteractionEnabled=%s\r\n", nl ? "" : "\r\n", grip ? "false" : "true");
    if (in) fclose(in);
    if (fclose(out) || rename(tmp, path)) { fprintf(stderr, "reload: cannot write vr/config.txt (%s)\n", strerror(errno)); return; }
    fprintf(stderr, "reload: %s\n", grip ? "left grip" : "by hand");
}
/* Which headset this is: 2 = Quest 2 (and Quest Pro: the same chip family), 3 = Quest 3 or Quest 3S (XR2 Gen 2,
 * about twice the graphics speed). Read from the system's own device name; everything this changes is taken only
 * when it says 3, so a Quest 2 runs exactly as before. L4D2_HEADSET=2 / 3 in env.txt is for tests. */
#include <sys/system_properties.h>
int host_headset(void) {
    static int g;
    if (!g) {
        char d[PROP_VALUE_MAX] = "", m[PROP_VALUE_MAX] = ""; const char *e = getenv("L4D2_HEADSET");
        __system_property_get("ro.product.device", d); __system_property_get("ro.product.model", m);
        g = !strcmp(d, "eureka") || !strcmp(d, "panther") || strstr(m, "Quest 3") ? 3 : 2;
        if (e && (atoi(e) == 2 || atoi(e) == 3)) g = atoi(e);
        fprintf(stderr, "headset: %s (%s): %s settings\n", m, d, g == 3 ? "Quest 3" : "Quest 2");
    }
    return g;
}
static void picture(void) {
    FILE *f = fopen(PIC_FILE, "rb");
    char line[256]; int highgfx = 0, handreload = 0, soft = 0, fast = 2, first = 1, smooth = 0, edges = 0, threads = 1, hostthr = 1;   /* hostthread on by default */   /* threads on by default */
    while (f && fgets(line, sizeof line, f)) {
        char *s = line; if (first && !strncmp(s, "\xef\xbb\xbf", 3)) s += 3;
        first = 0; s += strspn(s, " \t"); s[strcspn(s, " \t\r\n")] = 0;
        if (!*s || *s == '#') continue;
        if (!strcasecmp(s, "fast")) fast = 1; else if (!strcasecmp(s, "full")) fast = 0; else if (!strcasecmp(s, "lite")) fast = 2; else if (!strcasecmp(s, "edges")) edges = 1; else if (!strcasecmp(s, "smaller")) {} else if (!strcasecmp(s, "soft")) soft = 1; else if (!strcasecmp(s, "sharper")) { setenv("L4D2_EYE_SCALE", "0.72", 0); fprintf(stderr, "picture: sharper (eye size 0.72)\n"); } else if (!strcasecmp(s, "handreload")) handreload = 1; else if (!strcasecmp(s, "highgraphics")) highgfx = 1; else if (!strcasecmp(s, "mediumgraphics")) highgfx = 0; else if (!strcasecmp(s, "smooth")) smooth = 1; else if (!strcasecmp(s, "threads")) threads = 1; else if (!strcasecmp(s, "onethread")) threads = 0; else if (!strcasecmp(s, "hostthread")) hostthr = 1; else if (!strcasecmp(s, "nohostthread")) hostthr = 0; else if (!strcasecmp(s, "spacewarp")) { setenv("L4D2_WARP", "1", 0); fprintf(stderr, "picture: spacewarp\n"); } else if (!strcasecmp(s, "spacewarp36")) { setenv("L4D2_WARP", "1", 0); setenv("L4D2_EYE_SCALE", "0.55", 0); fprintf(stderr, "picture: spacewarp36 (eye size 0.55)\n"); } else fprintf(stderr, "picture: cannot read \"%s\"\n", s);
    }
    if (f) fclose(f);
    /* Quest 3 / 3S: the same picture setting as a Quest 2 (eye size 0.65 of what the headset recommends, so 1092x1144
     * on a 3S). Speed over sharpness: about 50-59 pictures a second against 39-45 at 0.8.
     * host_headset() is there for what should differ on a Quest 3; this line only writes it to the log */
    host_headset();
    /* Its system has Vulkan 1.3, so the Vulkan layer (vk13emu.c) stays out. Forcing it on (L4D2_VK13_EMU=1) was tried
     * on a 3S, 2026-12-26: graphics time about 15 ms a frame instead of 18, steady frame rates hardly different, and
     * multi-second stalls with sound cutting out in every run. Off until the stalls are understood */
    graphics_level(highgfx);
    grip_reload(!handreload);
    fprintf(stderr, "picture: %s%s%s\n", fast == 2 ? "lite" : fast ? "fast" : "full", smooth ? ", smooth" : "", edges || fast == 2 ? ", edges" : "");
    /* lite: a smaller picture, smoothed edges; full texture filtering again since
     * 2026-12-22 ; it was capped at 8 */
    if (fast == 2) { setenv("L4D2_EYE_SCALE", "0.65", 0); setenv("L4D2_LAYER", "8", 0); setenv("L4D2_ANISO", "16", 0); edges = 1;
        setenv("L4D2_LODBIAS", soft ? "0" : "-0.35", 0); setenv("L4D2_SHARPEN", soft ? "0" : "50", 0); }   /* a bit sharper, about free */
    if (edges) setenv("L4D2_EDGES", "1", 0);
    /* test: size of the made-up desktop (the game's hidden window), L4D2_DESKTOP=1600x1200 */
    { extern uint32_t g_screen_w, g_screen_h; const char *d = getenv("L4D2_DESKTOP"); unsigned dw = 0, dh = 0;
      if (d && sscanf(d, "%ux%u", &dw, &dh) == 2 && dw >= 640 && dh >= 480 && dw <= 3840 && dh <= 2160) { g_screen_w = dw; g_screen_h = dh; fprintf(stderr, "desktop: %ux%u\n", dw, dh); } }
    if (smooth) setenv("L4D2_WARP", "4", 0);
    if (hostthr) { setenv("L4D2_HOSTTHREAD", "2", 0); fprintf(stderr, "picture: hostthread\n"); }   /* host_thread_mode 2: shims_win_file.c threads_cfg; env L4D2_HOSTTHREAD=0 wins */
    /* threads (2026-12-18, being tried out): the engine draws on a second thread (mat_queue_mode 2). Needs the latched
     * eye submit (vr_xr_android.c), DXVK's pacer out of the way, and a game screen no wider than an eye picture
     * (1024x576): at 1280x720 the right part of the HUD (own health, ammo counter) is cut off in this mode. */
    { const char *e = getenv("L4D2_THREADS"); if (e) threads = atoi(e) != 0; }   /* env.txt: L4D2_THREADS=0 / 1 */
    if (threads) {
        char a[900]; const char *x = getenv("L4D2_ARGS");
        snprintf(a, sizeof a, "%s%s-w 1024 -h 576", x ? x : "", x ? " " : "");
        setenv("L4D2_ARGS", a, 1); setenv("L4D2_THREADS_CFG", "1", 1);   /* mat_queue_mode 2: shims_win_file.c threads_cfg */ setenv("DXVK_FRAME_PACE", "max-frame-latency", 0);
        fprintf(stderr, "picture: threads\n");
    }
    { char p[700]; const char *u = getenv("L4D2_USER_DIR"); snprintf(p, sizeof p, "%s/vr/config.txt", u ? u : "."); f = fopen(p, "rb");
      while (f && fgets(line, sizeof line, f)) if (!strncasecmp(line, "LeftHanded=true", 15)) setenv("L4D2_GUN_HAND", "0", 0);
      if (f) fclose(f); }
    if (fast) { setenv("L4D2_EYE_SCALE", "0.85", 0); setenv("L4D2_LAYER", "8", 0); }
}
static char port_dir[600];
void vrb_thread_hint(int renderer);   /* vr_xr_android.c */
static volatile pid_t game_tid;
int host_is_game_main(void) { return game_tid && (pid_t)syscall(SYS_gettid) == game_tid; }
static void *game_thread(void *p) {
    (void)p;
    first_start();
    multiplayer();
    picture();
    game_tid = (pid_t)syscall(SYS_gettid);
    vrb_thread_hint(0);
    char *argv[] = { "l4d2vr", "--mod", port_dir, GAME_DIR, 0 };
    int r = l4d2_main(4, argv);
    fprintf(stderr, "game main returned %d\n", r);
    exit(r);
    return 0;
}
static void on_cmd(struct android_app *app, int32_t cmd) {
    (void)app;
    if (cmd == APP_CMD_RESUME) resumed_count++;
    if (cmd == APP_CMD_DESTROY) { fprintf(stderr, "app destroyed\n"); _exit(0); }
}

void android_main(struct android_app *app) {
    g_app = app;
    const char *ext = app->activity->externalDataPath;
    log_start(ext);
    fprintf(stderr, "Left 4 Dead 2 VR (Quest port), game folder %s\n", GAME_DIR);
    { char u[600]; snprintf(u, sizeof u, "%s/User", ext); mkdirs(u); setenv("L4D2_USER_DIR", u, 0); }
    setenv("DXVK_LOG_PATH", ext, 0);
    setenv("DXVK_STATE_CACHE_PATH", ext, 0);
    { char p[512]; snprintf(p, sizeof p, "%s/env.txt", ext);
      FILE *f = fopen(p, "r"); char line[2048];
      while (f && fgets(line, sizeof line, f)) {
          line[strcspn(line, "\r\n")] = 0;
          if (line[0] == '#') continue;
          char *eq = strchr(line, '=');
          if (!eq) continue;
          *eq = 0; setenv(line, eq + 1, 1);
          fprintf(stderr, "env: %s=%s\n", line, eq + 1);
      }
      if (f) fclose(f); }
    snprintf(port_dir, sizeof port_dir, "%s/port", app->activity->internalDataPath);
    if (!unpack_port(app->activity->assetManager, port_dir)) fprintf(stderr, "no mod files: the game will stop at the file check\n");
    app->onAppCmd = on_cmd;
#ifdef L4D2_PGO_GEN
    /* profile-guided build, step 1 (build.ps1 -Pgo gen): the counters go to <files>/l4d2.profraw
     * every 60 s (cumulative), since the app only ever ends with _exit */
    { static char pf[600]; snprintf(pf, sizeof pf, "%s/l4d2.profraw", ext);
      extern void __llvm_profile_set_filename(const char *); __llvm_profile_set_filename(pf);
      pthread_t pt; pthread_create(&pt, 0, pgo_dump, pf); pthread_detach(pt); }
#endif
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64u << 20);
    pthread_t t; pthread_create(&t, &at, game_thread, 0);
    for (;;) {
        int ev; struct android_poll_source *src;
        while (ALooper_pollOnce(-1, 0, &ev, (void **)&src) >= 0) {
            if (src) src->process(app, src);
            if (app->destroyRequested) { fprintf(stderr, "destroy requested\n"); _exit(0); }
        }
    }
}

// FreeCam v1.2 (armeabi-v7a) - kamera gaya PC: arah kamera tetap di tempat terakhir digeser
extern "C" {
    void* dlopen(const char*, int);
    void* dlsym(void*, const char*);
    int __android_log_print(int, const char*, const char*, ...);
    void* fopen(const char*, const char*);
    int fclose(void*);
    int fputs(const char*, void*);
    int snprintf(char*, __SIZE_TYPE__, const char*, ...);
    struct TimeSpec { long sec; long nsec; };
    int clock_gettime(int, TimeSpec*);
}
#define EXPORT extern "C" __attribute__((visibility("default")))

struct ModInfo {
    char szGUID[48]; char szName[48]; char szVersion[24]; char szAuthor[48];
    unsigned short major, minor, revision, build;
};
static ModInfo modinfo = { "net.custom.freecam", "FreeCam", "1.2", "custom", 1, 2, 0, 0 };

static char logPath[512];
static void LOG(const char* msg) {
    __android_log_print(4, "FreeCam", "%s", msg);
    void* f = logPath[0] ? fopen(logPath, "a") : nullptr;
    if (f) { fputs(msg, f); fputs("\n", f); fclose(f); }
}

// Setelah geseran terakhir, biarkan game menghaluskan gerakan (jangan dikunci dulu)
static const unsigned SMOOTH_MS = 350;

typedef float (*M1)(float);
static M1 mcos, msin, msqrt;

static unsigned nowMs() {
    TimeSpec t; clock_gettime(1, &t);   // CLOCK_MONOTONIC
    return (unsigned)t.sec * 1000u + (unsigned)(t.nsec / 1000000);
}

// Offset CCam (libGTASA 32-bit). HIST = posisi kamera frame lalu (x,y)
enum { OFF_HIST1 = 0x1B0, OFF_HIST2 = 0x1BC,
       OFF_RESET = 0x0B, OFF_ALPHA = 0x84, OFF_ALPHA_SPEED = 0x88, OFF_BETA = 0x94, OFF_BETA_SPEED = 0x98 };
static float& F(void* cam, int off) { return *(float*)((char*)cam + off); }

static bool touched = false, forced = false, inCam = false;

typedef int (*AimFn)(void*, void*, bool*);
static AimFn origAimLR, origAimUD;
static int hookAimLR(void* pad, void* ped, bool* b) {
    int v = origAimLR(pad, ped, b);
    if (inCam && (short)v != 0) touched = true;
    return v;
}
static int hookAimUD(void* pad, void* ped, bool* b) {
    int v = origAimUD(pad, ped, b);
    if (inCam && (short)v != 0) touched = true;
    return v;
}

typedef int (*ForceFn)(void*);
static ForceFn origForce;
static int hookForce(void* pad) {
    int v = origForce(pad);
    if (inCam && (v & 0xff)) forced = true;
    return v;
}

struct State { void* cam; unsigned lastFrame, lastTouch; float alpha, beta; bool everTouched; };
static State ped, car;

typedef void (*CamFn)(void*, const void*, float, float, float, int);
static CamFn origPed, origCar;

// Game menghitung arah dari posisi kamera lama ke pemain (efek "ditarik tali").
// Posisi lama dipindah supaya segaris dengan arah yang dipilih pemain.
static void aimHistory(void* cam, int off, const float* target, float beta) {
    float* h = (float*)((char*)cam + off);
    float dx = h[0] - target[0], dy = h[1] - target[1];
    float d = msqrt(dx * dx + dy * dy);
    if (!(d > 0.05f && d < 200.0f)) return;
    h[0] = target[0] + d * mcos(beta);
    h[1] = target[1] + d * msin(beta);
}

static void follow(CamFn orig, State& s, void* cam, const void* v, float a, float b, float c, int flag) {
    unsigned now = nowMs();
    // frame pertama / kamera baru di-reset: biarkan game mengatur sudut awal
    bool fresh = s.cam != cam || now - s.lastFrame > 200 || *((unsigned char*)cam + OFF_RESET);
    if (fresh) s.everTouched = false;
    else {
        F(cam, OFF_ALPHA) = s.alpha;
        F(cam, OFF_BETA) = s.beta;
        aimHistory(cam, OFF_HIST1, (const float*)v, s.beta);
        aimHistory(cam, OFF_HIST2, (const float*)v, s.beta);
    }
    touched = forced = false;
    inCam = true;
    orig(cam, v, a, b, c, flag);
    inCam = false;
    s.cam = cam;
    s.lastFrame = now;
    if (touched) { s.everTouched = true; s.lastTouch = now; }
    // digeser / momentum / tombol lihat belakang: ikuti hasil game. Selain itu: tahan.
    if (fresh || forced || touched || (s.everTouched && now - s.lastTouch < SMOOTH_MS)) {
        s.alpha = F(cam, OFF_ALPHA);
        s.beta = F(cam, OFF_BETA);
        return;
    }
    F(cam, OFF_ALPHA) = s.alpha;
    F(cam, OFF_BETA) = s.beta;
    F(cam, OFF_ALPHA_SPEED) = 0.0f;
    F(cam, OFF_BETA_SPEED) = 0.0f;
}

static bool seenPed = false, seenCar = false;
static void hookPed(void* cam, const void* v, float a, float b, float c, int flag) {
    if (!seenPed) { seenPed = true; LOG("kamera jalan kaki aktif"); }
    follow(origPed, ped, cam, v, a, b, c, flag);
}
static void hookCar(void* cam, const void* v, float a, float b, float c, int flag) {
    if (!seenCar) { seenCar = true; LOG("kamera kendaraan aktif"); }
    follow(origCar, car, cam, v, a, b, c, flag);
}

EXPORT ModInfo* __GetModInfo() { return &modinfo; }

EXPORT void OnModLoad() {
    void* game = dlopen("libGTASA.so", 2);
    void* loader = dlopen("libAML.so", 2);
    auto getInterface = loader ? (void* (*)(const char*))dlsym(loader, "GetInterface") : nullptr;
    void* aml = getInterface ? getInterface("AMLInterface") : nullptr;
    if (!game || !aml) { LOG("libGTASA/AML tidak ketemu"); return; }
    void** vt = *(void***)aml;
    // IAML vtable: 1 = GetConfigPath, 6 = Hook(alamat, pengganti, &asli)
    typedef const char* (*PathFn)(void*);
    typedef bool (*HookFn)(void*, void*, void*, void**);
    snprintf(logPath, sizeof(logPath), "%s/freecam_log.txt", ((PathFn)vt[1])(aml));
    LOG("FreeCam 1.2 OnModLoad");
    void* fPed = dlsym(game, "_ZN4CCam20Process_FollowPed_SAERK7CVectorfffb");
    void* fCar = dlsym(game, "_ZN4CCam20Process_FollowCar_SAERK7CVectorfffb");
    void* lr = dlsym(game, "_ZN4CPad18AimWeaponLeftRightEP4CPedPb");
    void* ud = dlsym(game, "_ZN4CPad15AimWeaponUpDownEP4CPedPb");
    void* force = dlsym(game, "_ZN4CPad26GetForceCameraBehindPlayerEv");
    if (!fPed || !fCar || !lr || !ud || !force) { LOG("simbol kamera tidak ketemu"); return; }
    void* libm = dlopen("libm.so", 2);
    if (libm) { mcos = (M1)dlsym(libm, "cosf"); msin = (M1)dlsym(libm, "sinf"); msqrt = (M1)dlsym(libm, "sqrtf"); }
    if (!mcos || !msin || !msqrt) { LOG("libm tidak ketemu"); return; }
    HookFn hook = (HookFn)vt[6];
    // hook input dulu; kalau gagal, kamera jangan dikunci
    bool in = hook(aml, lr, (void*)hookAimLR, (void**)&origAimLR)
           && hook(aml, ud, (void*)hookAimUD, (void**)&origAimUD)
           && hook(aml, force, (void*)hookForce, (void**)&origForce);
    if (!in) { LOG("hook input GAGAL"); return; }
    bool a = hook(aml, fPed, (void*)hookPed, (void**)&origPed);
    bool b = hook(aml, fCar, (void*)hookCar, (void**)&origCar);
    LOG(a && b ? "hook kamera OK" : "hook kamera GAGAL");
}

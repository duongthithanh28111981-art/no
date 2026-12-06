#include <jni.h>
#include <dlfcn.h>
#include <unistd.h>
#include <sys/mman.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include <time.h>
#include <android/log.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "FFSoft", __VA_ARGS__)
#define RAD2DEG 57.29577951308232f

// ============================================================
// 1. BASE
// ============================================================
uintptr_t GetLibBase(const char* n) {
    void* h = dlopen(n, RTLD_NOW);
    if (!h) return 0;
    Dl_info i;
    if (dladdr(dlsym(h, "JNI_OnLoad"), &i) && i.dli_fbase)
        return (uintptr_t)i.dli_fbase;
    return 0;
}

// ============================================================
// 2. READ / WRITE
// ============================================================
template<typename T>
inline T ReadMem(uintptr_t a) { return *(T*)a; }

inline void WriteFloat(uintptr_t a, float v) {
    uintptr_t ps = sysconf(_SC_PAGESIZE);
    uintptr_t pg = a & ~(ps - 1);
    mprotect((void*)pg, ps * 2, PROT_READ | PROT_WRITE | PROT_EXEC);
    *(float*)a = v;
    __builtin___clear_cache((char*)a, (char*)(a + 4));
}

// ============================================================
// 3. STRUCT
// ============================================================
struct Vec3 { float x, y, z; };
inline Vec3 Sub(Vec3 a, Vec3 b){ return {a.x-b.x, a.y-b.y, a.z-b.z}; }
inline float Len(Vec3 v){ return sqrtf(v.x*v.x+v.y*v.y+v.z*v.z); }

struct Camera {
    char  pad0[0x10];
    Vec3  pos;      // 0x10
    char  pad1[0x30];
    float pitch;    // 0x40
    float yaw;      // 0x44
};

struct Player {
    char  pad0[0x20];
    Vec3  origin;   // 0x20
    char  pad1[0x60];
    Vec3  head;     // 0x80
    char  pad2[0x10];
    int   team;     // 0x9C
    int   hp;       // 0xA0
    int   dead;     // 0xA4
};

// ============================================================
// 4. OFFSET — update mỗi patch
// ============================================================
struct Offsets {
    uintptr_t camPtr      = 0x00A0F3C8;
    uintptr_t playerList  = 0x00A15A00;
    uintptr_t playerCount = 0x00A15A08;

    uint32_t  camPitch = 0x40, camYaw = 0x44;
    uint32_t  plHead   = 0x80, plTeam = 0x9C, plHp = 0xA0, plDead = 0xA4;
};
static Offsets O;

// ============================================================
// 5. CONFIG NHẸ TÂM
// ============================================================
struct SoftConfig {
    bool  enabled  = true;
    float fov      = 45.0f;   // chỉ khóa khi tâm gần (nhẹ)
    float smooth   = 18.0f;   // CAO = kéo cực êm
    float maxDist  = 120.0f;  // chỉ hỗ trợ gần
    float strength = 0.35f;   // 0.1 = nhẹ, 1.0 = mạnh
    int   sleepMs  = 16;      // 60Hz, êm
    int   myTeam   = 0;
};
static SoftConfig S;

// ============================================================
// 6. MATH
// ============================================================
inline float NormAng(float a){
    while (a > 180.f)  a -= 360.f;
    while (a < -180.f) a += 360.f;
    return a;
}

void CalcAngle(const Vec3& s, const Vec3& d, float& p, float& y) {
    Vec3 v = Sub(d, s);
    float hyp = sqrtf(v.x*v.x + v.y*v.y);
    p = atan2f(-v.z, hyp) * RAD2DEG;
    y = atan2f(v.x, v.y) * RAD2DEG;
}

// ============================================================
// 7. FIND TARGET — chỉ khi tâm gần
// ============================================================
Player* FindNearestToCrosshair(uintptr_t base, Camera* cam, float& outFov) {
    int n = ReadMem<int>(base + O.playerCount);
    if (n <= 0 || n > 128) return nullptr;

    uintptr_t list = base + O.playerList;
    Player* best = nullptr;
    outFov = S.fov;

    for (int i = 0; i < n; i++) {
        Player* p = ReadMem<Player*>(list + i * 8);
        if (!p) continue;

        int hp   = ReadMem<int>((uintptr_t)p + O.plHp);
        int team = ReadMem<int>((uintptr_t)p + O.plTeam);
        int dead = ReadMem<int>((uintptr_t)p + O.plDead);
        if (hp <= 0 || dead || team == S.myTeam) continue;

        Vec3 head = ReadMem<Vec3>((uintptr_t)p + O.plHead);
        if (head.x == 0 && head.y == 0 && head.z == 0) continue;

        float dist = Len(Sub(head, cam->pos));
        if (dist < 1.f || dist > S.maxDist) continue;

        float wp, wy;
        CalcAngle(cam->pos, head, wp, wy);
        float dP = NormAng(wp - cam->pitch);
        float dY = NormAng(wy - cam->yaw);
        float fov = sqrtf(dP*dP + dY*dY);

        if (fov < outFov) { outFov = fov; best = p; }
    }
    return best;
}

// ============================================================
// 8. KÉO NHẸ — chỉ 1 phần nhỏ hướng tới target
// ============================================================
void SoftDrag(Camera* cam, Player* tgt) {
    Vec3 head = ReadMem<Vec3>((uintptr_t)tgt + O.plHead);

    float wp, wy;
    CalcAngle(cam->pos, head, wp, wy);

    uintptr_t pAddr = (uintptr_t)cam + O.camPitch;
    uintptr_t yAddr = (uintptr_t)cam + O.camYaw;

    float curP = ReadMem<float>(pAddr);
    float curY = ReadMem<float>(yAddr);

    // lực kéo nhỏ = delta / smooth * strength
    float stepP = NormAng(wp - curP) / S.smooth * S.strength;
    float stepY = NormAng(wy - curY) / S.smooth * S.strength;

    // jitter nhẹ để tự nhiên
    float jP = ((rand() % 100) - 50) / 400.0f;  // ±0.125°
    float jY = ((rand() % 100) - 50) / 400.0f;

    float newP = curP + stepP + jP;
    if (newP >  89.f) newP =  89.f;
    if (newP < -89.f) newP = -89.f;

    WriteFloat(pAddr, newP);
    WriteFloat(yAddr, NormAng(curY + stepY + jY));
}

// ============================================================
// 9. THREAD
// ============================================================
void* SoftThread(void*) {
    sleep(15);

    uintptr_t base = GetLibBase("libil2cpp.so");
    if (!base) { LOG("base fail"); return nullptr; }
    LOG("soft drag base 0x%lx", base);

    srand((unsigned)time(nullptr));

    while (true) {
        if (!S.enabled) { usleep(100000); continue; }

        Camera* cam = ReadMem<Camera*>(base + O.camPtr);
        if (!cam) { usleep(50000); continue; }

        float bestFov = 0.f;
        Player* t = FindNearestToCrosshair(base, cam, bestFov);
        if (t) SoftDrag(cam, t);

        usleep(S.sleepMs * 1000);
    }
    return nullptr;
}

// ============================================================
// 10. JNI
// ============================================================
extern "C" JNIEXPORT void JNICALL
Java_com_ffsoft_Menu_setEnabled(JNIEnv*, jobject, jboolean v)  { S.enabled = v; }
extern "C" JNIEXPORT void JNICALL
Java_com_ffsoft_Menu_setStrength(JNIEnv*, jobject, jint v)     { S.strength = v / 100.0f; }
extern "C" JNIEXPORT void JNICALL
Java_com_ffsoft_Menu_setSmooth(JNIEnv*, jobject, jint v)       { S.smooth = v <= 0 ? 1.f : (float)v; }
extern "C" JNIEXPORT void JNICALL
Java_com_ffsoft_Menu_setFov(JNIEnv*, jobject, jint v)          { S.fov = (float)v; }
extern "C" JNIEXPORT void JNICALL
Java_com_ffsoft_Menu_setTeam(JNIEnv*, jobject, jint v)         { S.myTeam = v; }

// ============================================================
// 11. CONSTRUCTOR
// ============================================================
__attribute__((constructor))
void Load() {
    LOG("FFSoft drag loaded");
    pthread_t t;
    pthread_create(&t, nullptr, SoftThread, nullptr);
    pthread_detach(t);
}
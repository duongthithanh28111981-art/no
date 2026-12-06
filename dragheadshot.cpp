#include <jni.h>
#include <dlfcn.h>
#include <unistd.h>
#include <sys/mman.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <android/log.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "FFDrag", __VA_ARGS__)
#define RAD2DEG 57.29577951308232f
#define DEG2RAD 0.017453292519943295f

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
// 2. READ / WRITE (bypass mprotect)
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

inline void WriteInt(uintptr_t a, int v) {
    uintptr_t ps = sysconf(_SC_PAGESIZE);
    uintptr_t pg = a & ~(ps - 1);
    mprotect((void*)pg, ps * 2, PROT_READ | PROT_WRITE | PROT_EXEC);
    *(int*)a = v;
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
    char  pad2[0x20];
    float fov;      // 0x68
};

struct Player {
    char  pad0[0x20];
    Vec3  origin;   // 0x20
    char  pad1[0x30];
    Vec3  velocity; // 0x60  (dùng cho prediction)
    char  pad2[0x10];
    Vec3  head;     // 0x80  (bone head, có thể là mảng bone)
    char  pad3[0x10];
    int   team;     // 0x9C
    int   hp;       // 0xA0
    int   isDead;   // 0xA4
};

// ============================================================
// 4. OFFSET — FREDDY UPDATE MỖI PATCH
// ============================================================
struct Offsets {
    uintptr_t camPtr       = 0x00A0F3C8;
    uintptr_t playerList   = 0x00A15A00;
    uintptr_t playerCount  = 0x00A15A08;
    uintptr_t localPlayer  = 0x00A0C9B0;
    uintptr_t fireFlag     = 0x00A0F6A0; // nếu patch này có

    // Camera field
    uint32_t camPos = 0x10, camPitch = 0x40, camYaw = 0x44, camFov = 0x68;

    // Player field
    uint32_t plVel  = 0x60;
    uint32_t plHead = 0x80;
    uint32_t plTeam = 0x9C;
    uint32_t plHp   = 0xA0;
    uint32_t plDead = 0xA4;

    // Spread/recoil field (nếu game cho ghi)
    uint32_t spread = 0x01D0;
    uint32_t recoil = 0x01D4;
};
static Offsets O;

// ============================================================
// 5. CONFIG
// ============================================================
struct DragConfig {
    bool  enabled     = true;
    bool  autoFire    = true;
    bool  predOn      = true;
    bool  spreadNull  = true;
    bool  recoilNull  = true;
    float fov         = 90.0f;   // độ
    float smooth      = 2.5f;    // 1 = snap 100%
    float maxDist     = 220.0f;
    float bulletSpeed = 700.0f;  // m/s (FF AR ~700)
    float bulletGrav  = 9.8f;
    float headYOffset = 0.05f;   // cộng thêm lên bone head
    int   sleepMs     = 6;
    int   myTeam      = 0;
};
static DragConfig D;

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
// 7. PREDICTION — bắn đón đầu (lead shot)
// ============================================================
Vec3 PredictHead(const Vec3& myPos, const Vec3& tgtHead, Vec3 tgtVel) {
    if (!D.predOn) return tgtHead;

    Vec3 d = Sub(tgtHead, myPos);
    float dist = Len(d);
    float t = dist / D.bulletSpeed;         // thời gian đạn bay

    Vec3 lead;
    lead.x = tgtHead.x + tgtVel.x * t;
    lead.y = tgtHead.y + tgtVel.y * t;
    // bù drop: 0.5 * g * t^2
    lead.z = tgtHead.z + tgtVel.z * t + 0.5f * D.bulletGrav * t * t;

    // bù head offset nhỏ
    lead.z += D.headYOffset;
    return lead;
}

// ============================================================
// 8. NULL SPREAD / RECOIL
// ============================================================
void NullWeaponStats(Camera* cam) {
    if (D.spreadNull)
        WriteFloat((uintptr_t)cam + O.spread, 0.0f);
    if (D.recoilNull)
        WriteFloat((uintptr_t)cam + O.recoil, 0.0f);
}

// ============================================================
// 9. FIND TARGET (gần tâm nhất)
// ============================================================
Player* FindTarget(uintptr_t base, Camera* cam, float& outFov) {
    int n = ReadMem<int>(base + O.playerCount);
    if (n <= 0 || n > 128) return nullptr;

    uintptr_t list = base + O.playerList;
    Player* best = nullptr;
    outFov = D.fov;

    for (int i = 0; i < n; i++) {
        Player* p = ReadMem<Player*>(list + i * 8);
        if (!p) continue;

        int hp   = ReadMem<int>((uintptr_t)p + O.plHp);
        int team = ReadMem<int>((uintptr_t)p + O.plTeam);
        int dead = ReadMem<int>((uintptr_t)p + O.plDead);
        if (hp <= 0 || dead || team == D.myTeam) continue;

        Vec3 head = ReadMem<Vec3>((uintptr_t)p + O.plHead);
        if (head.x == 0 && head.y == 0 && head.z == 0) continue;

        float dist = Len(Sub(head, cam->pos));
        if (dist < 1.f || dist > D.maxDist) continue;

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
// 10. DRAG + FIRE
// ============================================================
void DragAndFire(Camera* cam, Player* tgt) {
    Vec3 head  = ReadMem<Vec3>((uintptr_t)tgt + O.plHead);
    Vec3 vel   = ReadMem<Vec3>((uintptr_t)tgt + O.plVel);
    Vec3 aimPt = PredictHead(cam->pos, head, vel);

    float wp, wy;
    CalcAngle(cam->pos, aimPt, wp, wy);

    uintptr_t pAddr = (uintptr_t)cam + O.camPitch;
    uintptr_t yAddr = (uintptr_t)cam + O.camYaw;

    float curP = ReadMem<float>(pAddr);
    float curY = ReadMem<float>(yAddr);

    float stepP = NormAng(wp - curP) / D.smooth;
    float stepY = NormAng(wy - curY) / D.smooth;

    float newP = curP + stepP;
    if (newP >  89.f) newP =  89.f;
    if (newP < -89.f) newP = -89.f;

    WriteFloat(pAddr, newP);
    WriteFloat(yAddr, NormAng(curY + stepY));

    // fire nếu tâm đã gần head (< 1.5°)
    float remP = fabsf(NormAng(wp - newP));
    float remY = fabsf(NormAng(wy - (curY + stepY)));
    bool onTarget = (remP < 1.5f && remY < 1.5f);

    if (D.autoFire && onTarget) {
        uintptr_t fAddr = (uintptr_t)cam + (O.fireFlag & 0xFFFF);
        WriteInt(fAddr, 1);
        usleep(25000);
        WriteInt(fAddr, 0);
    }
}

// ============================================================
// 11. THREAD
// ============================================================
void* DragThread(void*) {
    sleep(15);

    uintptr_t base = GetLibBase("libil2cpp.so");
    if (!base) { LOG("base fail"); return nullptr; }
    LOG("base 0x%lx", base);

    while (true) {
        if (!D.enabled) { usleep(100000); continue; }

        Camera* cam = ReadMem<Camera*>(base + O.camPtr);
        if (!cam) { usleep(50000); continue; }

        NullWeaponStats(cam);

        float bestFov = 0.f;
        Player* t = FindTarget(base, cam, bestFov);
        if (t) DragAndFire(cam, t);

        usleep(D.sleepMs * 1000);
    }
    return nullptr;
}

// ============================================================
// 12. JNI
// ============================================================
extern "C" JNIEXPORT void JNICALL
Java_com_ffdrag_Menu_setEnabled(JNIEnv*, jobject, jboolean v)    { D.enabled = v; }
extern "C" JNIEXPORT void JNICALL
Java_com_ffdrag_Menu_setSmooth(JNIEnv*, jobject, jint v)         { D.smooth = v <= 0 ? 1.f : (float)v; }
extern "C" JNIEXPORT void JNICALL
Java_com_ffdrag_Menu_setFov(JNIEnv*, jobject, jint v)            { D.fov = (float)v; }
extern "C" JNIEXPORT void JNICALL
Java_com_ffdrag_Menu_setAutoFire(JNIEnv*, jobject, jboolean v)   { D.autoFire = v; }
extern "C" JNIEXPORT void JNICALL
Java_com_ffdrag_Menu_setPrediction(JNIEnv*, jobject, jboolean v) { D.predOn = v; }
extern "C" JNIEXPORT void JNICALL
Java_com_ffdrag_Menu_setSpreadNull(JNIEnv*, jobject, jboolean v) { D.spreadNull = v; }
extern "C" JNIEXPORT void JNICALL
Java_com_ffdrag_Menu_setRecoilNull(JNIEnv*, jobject, jboolean v) { D.recoilNull = v; }
extern "C" JNIEXPORT void JNICALL
Java_com_ffdrag_Menu_setTeam(JNIEnv*, jobject, jint v)           { D.myTeam = v; }

// ============================================================
// 13. CONSTRUCTOR
// ============================================================
__attribute__((constructor))
void Load() {
    LOG("FFDrag headshot loaded");
    pthread_t t;
    pthread_create(&t, nullptr, DragThread, nullptr);
    pthread_detach(t);
}
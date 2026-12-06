#include <jni.h>
#include <dlfcn.h>
#include <unistd.h>
#include <sys/mman.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <android/log.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "FFAim", __VA_ARGS__)
#define RAD2DEG 57.29577951308232f

// ============================================================
// 1. BASE LIB
// ============================================================
uintptr_t GetLibBase(const char* libName) {
    void* handle = dlopen(libName, RTLD_NOW);
    if (!handle) return 0;
    Dl_info info;
    if (dladdr(dlsym(handle, "JNI_OnLoad"), &info) && info.dli_fbase)
        return (uintptr_t)info.dli_fbase;
    return 0;
}

// ============================================================
// 2. READ / WRITE (mprotect bypass)
// ============================================================
template<typename T>
T ReadMem(uintptr_t addr) {
    return *(T*)addr;
}

void WriteFloat(uintptr_t addr, float value) {
    uintptr_t pageSize  = sysconf(_SC_PAGESIZE);
    uintptr_t pageStart = addr & ~(pageSize - 1);
    mprotect((void*)pageStart, pageSize * 2,
             PROT_READ | PROT_WRITE | PROT_EXEC);
    *(float*)addr = value;
    __builtin___clear_cache((char*)addr, (char*)(addr + sizeof(float)));
}

// ============================================================
// 3. STRUCT
// ============================================================
struct Vec3 { float x, y, z; };

struct Camera {
    char   pad0[0x10];
    Vec3   position;      // offset 0x10 (chỉnh theo game thật)
    char   pad1[0x30];
    float  pitch;         // offset 0x40
    float  yaw;           // offset 0x44
    char   pad2[0x20];
    float  fov;           // offset 0x68
};

struct Player {
    char   pad0[0x20];
    Vec3   origin;        // offset 0x20
    char   pad1[0x40];
    Vec3   head;          // offset 0x60
    char   pad2[0x10];
    int    team;          // offset 0x74
    int    health;        // offset 0x78
    char   pad3[0x100];
};

// ============================================================
// 4. OFFSET — FREDDY UPDATE THEO PATCH
// ============================================================
struct Offsets {
    uintptr_t cameraPtr       = 0x00A0F3C8; // base+offset -> Camera*
    uintptr_t playerListBase  = 0x00A15A00; // base+offset -> Player*[]
    uintptr_t playerListCount = 0x00A15A08; // base+offset -> int

    // offset bên trong struct
    uint32_t  camPos   = 0x10;
    uint32_t  camPitch = 0x40;
    uint32_t  camYaw   = 0x44;

    uint32_t  plHead    = 0x60;
    uint32_t  plTeam    = 0x74;
    uint32_t  plHealth  = 0x78;
};
static Offsets O;

// ============================================================
// 5. CẤU HÌNH AIM (runtime, sau này nối JNI menu)
// ============================================================
struct AimConfig {
    bool   enabled  = true;
    bool   autoFire = false;
    float  fov      = 100.0f;   // px
    float  smooth   = 3.5f;     // 1 = khóa tức thời
    float  maxDist  = 200.0f;   // m
    int    team     = 0;        // team local
    float  sleepMs  = 8.0f;     // tick
};
static AimConfig A;

// ============================================================
// 6. MATH
// ============================================================
inline Vec3 Sub(Vec3 a, Vec3 b){ return {a.x-b.x, a.y-b.y, a.z-b.z}; }
inline float Len(Vec3 v){ return sqrtf(v.x*v.x + v.y*v.y + v.z*v.z); }

// góc cần xoay (pitch, yaw) từ camera -> target
void CalcAngle(const Vec3& src, const Vec3& dst, float& outPitch, float& outYaw) {
    Vec3 d = Sub(dst, src);
    float hyp = sqrtf(d.x*d.x + d.y*d.y);
    outPitch = atan2f(-d.z, hyp) * RAD2DEG;
    outYaw   = atan2f(d.x, d.y)  * RAD2DEG;
    if (outYaw < 0) outYaw += 360.f;
}

// chuẩn hóa góc về [-180, 180]
inline float NormAngle(float a){
    while (a > 180.f)  a -= 360.f;
    while (a < -180.f) a += 360.f;
    return a;
}

// ============================================================
// 7. CHỌN MỤC TIÊU
// ============================================================
Player* FindTarget(uintptr_t base, Camera* cam, float& outBestFov) {
    int count = ReadMem<int>(base + O.playerListCount);
    if (count <= 0 || count > 128) return nullptr;

    uintptr_t listAddr = base + O.playerListBase;
    Player* best = nullptr;
    outBestFov   = A.fov;

    for (int i = 0; i < count; i++) {
        Player* p = ReadMem<Player*>(listAddr + i * 8);
        if (!p) continue;

        int hp   = ReadMem<int>((uintptr_t)p + O.plHealth);
        int team = ReadMem<int>((uintptr_t)p + O.plTeam);
        if (hp <= 0 || hp > 1000) continue;
        if (team == A.team)       continue;

        Vec3 head = ReadMem<Vec3>((uintptr_t)p + O.plHead);
        if (head.x == 0 && head.y == 0 && head.z == 0) continue;

        float dist = Len(Sub(head, cam->position));
        if (dist < 1.f || dist > A.maxDist) continue;

        // tính góc (world) rồi so với góc camera hiện tại
        float wantPitch, wantYaw;
        CalcAngle(cam->position, head, wantPitch, wantYaw);

        float dPitch = NormAngle(wantPitch - cam->pitch);
        float dYaw   = NormAngle(wantYaw   - cam->yaw  );

        // FOV dạng độ — càng nhỏ càng gần tâm
        float fovDeg = sqrtf(dPitch*dPitch + dYaw*dYaw);

        if (fovDeg < outBestFov) {
            outBestFov = fovDeg;
            best       = p;
        }
    }
    return best;
}

// ============================================================
// 8. KÉO TÂM
// ============================================================
void AimAt(Camera* cam, const Vec3& head) {
    float wantPitch, wantYaw;
    CalcAngle(cam->position, head, wantPitch, wantYaw);

    uintptr_t pitchAddr = (uintptr_t)cam + O.camPitch;
    uintptr_t yawAddr   = (uintptr_t)cam + O.camYaw;

    float curPitch = ReadMem<float>(pitchAddr);
    float curYaw   = ReadMem<float>(yawAddr);

    float dPitch = NormAngle(wantPitch - curPitch) / A.smooth;
    float dYaw   = NormAngle(wantYaw   - curYaw  ) / A.smooth;

    // tránh pitch vượt 89 độ (game clamp)
    float newPitch = curPitch + dPitch;
    if (newPitch >  89.f) newPitch =  89.f;
    if (newPitch < -89.f) newPitch = -89.f;

    WriteFloat(pitchAddr, newPitch);
    WriteFloat(yawAddr,   NormAngle(curYaw + dYaw));

    // auto-fire (nếu game cho phép ghi trực tiếp fire flag)
    if (A.autoFire) {
        // Ví dụ nếu có con trỏ fire flag ở camera+0x200
        // uintptr_t fireFlag = (uintptr_t)cam + 0x200;
        // *(uint8_t*)fireFlag = 1;
        // usleep(20000);
        // *(uint8_t*)fireFlag = 0;
    }
}

// ============================================================
// 9. THREAD CHÍNH
// ============================================================
void* DragThread(void*) {
    sleep(15); // đợi game vào sảnh

    uintptr_t base = GetLibBase("libil2cpp.so");
    if (!base) { LOG("libil2cpp not found"); return nullptr; }

    LOG("libil2cpp base: 0x%lx", base);

    while (true) {
        if (!A.enabled) { usleep(100000); continue; }

        Camera* cam = ReadMem<Camera*>(base + O.cameraPtr);
        if (!cam) { usleep(50000); continue; }

        float bestFov = 0;
        Player* target = FindTarget(base, cam, bestFov);
        if (target) {
            Vec3 head = ReadMem<Vec3>((uintptr_t)target + O.plHead);
            AimAt(cam, head);
        }

        usleep((useconds_t)(A.sleepMs * 1000));
    }
    return nullptr;
}

// ============================================================
// 10. JNI — menu gọi vào
// ============================================================
extern "C" JNIEXPORT void JNICALL
Java_com_ffaim_Menu_setEnabled(JNIEnv*, jobject, jboolean v) { A.enabled = v; }

extern "C" JNIEXPORT void JNICALL
Java_com_ffaim_Menu_setFov(JNIEnv*, jobject, jint v)        { A.fov = (float)v; }

extern "C" JNIEXPORT void JNICALL
Java_com_ffaim_Menu_setSmooth(JNIEnv*, jobject, jint v)     { A.smooth = v <= 0 ? 1.f : (float)v; }

extern "C" JNIEXPORT void JNICALL
Java_com_ffaim_Menu_setTeam(JNIEnv*, jobject, jint v)       { A.team = v; }

extern "C" JNIEXPORT void JNICALL
Java_com_ffaim_Menu_setAutoFire(JNIEnv*, jobject, jboolean v){ A.autoFire = v; }

// ============================================================
// 11. CONSTRUCTOR
// ============================================================
__attribute__((constructor))
void Load() {
    LOG("FFAim loaded");
    pthread_t t;
    pthread_create(&t, nullptr, DragThread, nullptr);
    pthread_detach(t);
}
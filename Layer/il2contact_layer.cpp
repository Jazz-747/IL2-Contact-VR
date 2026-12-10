// XR_APILAYER_IL2CONTACT: тонкий OpenXR API layer.
// Задача: добавить XR_EXT_hand_tracking, каждый кадр (xrEndFrame) снять позы
// головы и ключевых суставов обеих рук в STAGE-пространстве и отправить их
// UDP-пакетом на 127.0.0.1:4410. Никакой логики здесь нет, вся логика в Python.
//
// Лог: %LOCALAPPDATA%\IL2Contact\layer.log

#define XR_NO_PROTOTYPES
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#include <d3d11.h>
#include <d3d12.h>
#include <unknwn.h>

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// Версия слоя: номер берётся из SYS\\layer\\layer_version.txt (его подставляет sys_tool.pyw ключами /DLAYER_VER_*).
#ifndef LAYER_VER_MAJOR
#define LAYER_VER_MAJOR 0
#define LAYER_VER_MINOR 0
#define LAYER_VER_PATCH 0
#endif
#define IL2C_XS(x) #x
#define IL2C_S(x) IL2C_XS(x)
#define LAYER_VERSION_STR IL2C_S(LAYER_VER_MAJOR) "." IL2C_S(LAYER_VER_MINOR) "." IL2C_S(LAYER_VER_PATCH)

namespace {

constexpr uint16_t kPort = 4410;
constexpr uint32_t kMagic = 0x48324C49;  // байты "IL2H"
constexpr uint32_t kVersion = 1;

// Суставы, которые уходят в Python (порядок важен, он зашит в receiver.py).
constexpr XrHandJointEXT kJoints[8] = {
    XR_HAND_JOINT_PALM_EXT,          // 0
    XR_HAND_JOINT_INDEX_PROXIMAL_EXT,  // 1
    XR_HAND_JOINT_INDEX_TIP_EXT,       // 2
    XR_HAND_JOINT_MIDDLE_PROXIMAL_EXT, // 3
    XR_HAND_JOINT_MIDDLE_TIP_EXT,      // 4
    XR_HAND_JOINT_RING_TIP_EXT,        // 5
    XR_HAND_JOINT_LITTLE_TIP_EXT,      // 6
    XR_HAND_JOINT_THUMB_TIP_EXT,       // 7
};

#pragma pack(push, 1)
struct HandPkt {
    uint32_t active;   // 1 = рука отслеживается и все 8 суставов валидны
    float j[8][3];     // x, y, z в метрах, STAGE
};
struct Pkt {           // 256 байт
    uint32_t magic;
    uint32_t version;
    uint64_t frame;
    int64_t xrTime;    // displayTime кадра, нс
    uint32_t headValid;
    float head[7];     // x, y, z, qx, qy, qz, qw
    HandPkt hand[2];   // 0 = левая, 1 = правая
};
#pragma pack(pop)
static_assert(sizeof(Pkt) == 256, "размер пакета должен быть 256 байт");

// --- состояние -------------------------------------------------------------
PFN_xrGetInstanceProcAddr g_next = nullptr;
XrInstance g_inst = XR_NULL_HANDLE;
XrSession g_session = XR_NULL_HANDLE;
XrSpace g_stage = XR_NULL_HANDLE;
XrSpace g_view = XR_NULL_HANDLE;
XrHandTrackerEXT g_ht[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
bool g_handExt = false;

// --- контроллеры (версия слоя 2.0): для шлемов без трекинга рук (PICO через Virtual Desktop и др.) ---
// Слой добавляет в привязки игры свои действия (поза aim, курок, грип, кнопка A/X): в xrSuggestInteractionProfileBindings дописываются
// наши привязки ТОЛЬКО к профилям, которые игра предложила сама (иначе рантайм мог бы выбрать профиль, которого у игры нет),
// в xrAttachSessionActionSets и xrSyncActions добавляется наш набор действий. Состояние уходит в Python пакетом CTRL (отдельно от пакета рук).
// В режиме «контроллеры» (команда Python) ведущий контроллер подставляется в пакет вместо руки: кончик = поза aim + смещение вперёд.
#pragma pack(push, 1)
struct CtlHand {
    uint32_t active;    // 1 = поза контроллера валидна
    float tip[3];       // край контроллера (STAGE, м)
    float trigger;      // курок 0..1
    float grip;         // грип 0..1
    uint32_t buttons;   // бит 0 = кнопка A (правый) / X (левый)
};
struct CtlPkt {         // 76 байт
    uint32_t magic;     // 0x4C525443
    uint32_t version;   // 1
    uint64_t frame;
    uint32_t flags;     // бит 0 = слой сейчас подставляет контроллер вместо руки (режим «контроллеры» или авто без рук)
    CtlHand hand[2];    // 0 = левый, 1 = правый
};
#pragma pack(pop)
static_assert(sizeof(CtlPkt) == 76, "размер пакета контроллеров должен быть 76 байт");
constexpr uint32_t kCtlMagic = 0x4C525443;
struct CtlIn {
    float trig = 0, grip = 0;
    bool prim = false;
};
XrActionSet g_cSet = XR_NULL_HANDLE;
XrAction g_cAim = XR_NULL_HANDLE, g_cTrig = XR_NULL_HANDLE, g_cGrip = XR_NULL_HANDLE, g_cPrim = XR_NULL_HANDLE;
XrPath g_cHand[2] = {XR_NULL_PATH, XR_NULL_PATH};
XrSpace g_cSpace[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
bool g_cAttached = false;
CtlIn g_ctlIn[2];
CtlHand g_ctlOut[2];
bool g_ctlLastActive[2] = {false, false};
int g_ctlAct[2][3] = {{-1, -1, -1}, {-1, -1, -1}};  // isActive действий курок/грип/A по рукам (для журнала)
void ctlReadStates(XrSession session);
uint64_t g_ctlGameSyncs = 0, g_ctlSyncFrame = 0, g_ctlOwnSyncs = 0;
float g_ctlLogVal[2][3] = {{0, 0, 0}, {0, 0, 0}};
XrVector3f g_ctlLastTip[2] = {};
ULONGLONG g_ctlLastOk[2] = {0, 0};
unsigned g_ctlFlags[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
std::string g_ctlBound[2];
int g_ctlBtn[2][3] = {{0, 0, 0}, {0, 0, 0}};         // нажато ли (для журнала)
int g_ctlLogMode = -1, g_ctlLogHand = -1, g_ctlLogSub = -1;
std::string g_ctlLogProf[2];
int g_ctlSyncN = 0;
uint8_t g_ctlMode = 0;       // команда Python: 0 = руки, 1 = контроллеры, 2 = авто (контроллер, если рук нет дольше 0,7 с)
bool g_ctlSub = false;       // сейчас контроллер подставляется вместо руки
ULONGLONG g_realHandMs = 0;  // когда в последний раз была отслежена настоящая рука
uint8_t g_ctlHand = 2;       // ведущий контроллер: 0 левый, 1 правый, 2 оба, 255 никакой (все лежат)
float g_ctlTipM = 0.05f;     // смещение края контроллера вперёд от позы aim, м

// --- маркер кончика пальца: маленький квад-слой с точкой, рисуется поверх кадра игры ---
// Включён по умолчанию; отключить: переменная окружения IL2CONTACT_MARKER=0.
// Показывается только когда рука отслеживается >30 кадров подряд и палец вытянут.
// Текстура-атлас 3*kMarkerPx x kMarkerPx: левая ячейка = маркер левой руки, средняя = правой (у каждой своё кольцо), правая = точка взгляда (основной цвет и вид маркера, без кольца и сектора).
// Масштаб 3200 пикс/м как раньше (64 пикс = 2 см): внутри диск маркера, снаружи кольцо заполнения при задержке.
constexpr int kMarkerPx = 96;
constexpr float kMarkerSize = 0.03f;  // сторона квада одной руки, м (при размере маркера 18 мм)
struct MarkerState {
    bool show = false;
    XrVector3f pos{0, 0, 0};
    int activeFrames = 0;
    int miss = 0;               // подряд кадров без валидной руки (короткие пропуски трекинга не сбрасывают прогрев)
    bool pointing = false;      // жест «указывает» с гистерезисом (как в hands.py)
    ULONGLONG pointMs = 0;      // когда жест в последний раз был «сырым»
};
constexpr int kWarmFrames = 10;  // кадров устойчивого трекинга до показа маркера (было 30)
constexpr int kMaxMiss = 8;      // сколько кадров подряд без руки терпим, не сбрасывая прогрев
MarkerState g_mk[2];
XrQuaternionf g_headQ{0, 0, 0, 1};
XrVector3f g_headP{0, 0, 0};
bool g_headOk = false;
bool g_markerEnabled = true;
bool g_markerReady = false;
bool g_mbgra = false;
int64_t g_mfmt = 0;
ID3D11Device* g_dev = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
XrSwapchain g_msc = XR_NULL_HANDLE;
std::vector<void*> g_mtex;  // ID3D11Texture2D* (DirectX 11) или ID3D12Resource* (DirectX 12)

PFN_xrCreateSession n_xrCreateSession = nullptr;
PFN_xrDestroySession n_xrDestroySession = nullptr;
PFN_xrDestroyInstance n_xrDestroyInstance = nullptr;
PFN_xrEndFrame n_xrEndFrame = nullptr;
PFN_xrCreateReferenceSpace n_xrCreateReferenceSpace = nullptr;
PFN_xrDestroySpace n_xrDestroySpace = nullptr;
PFN_xrLocateSpace n_xrLocateSpace = nullptr;
PFN_xrLocateViews n_xrLocateViews = nullptr;
PFN_xrCreateHandTrackerEXT n_xrCreateHandTrackerEXT = nullptr;
PFN_xrDestroyHandTrackerEXT n_xrDestroyHandTrackerEXT = nullptr;
PFN_xrLocateHandJointsEXT n_xrLocateHandJointsEXT = nullptr;
PFN_xrGetInstanceProperties n_xrGetInstanceProperties = nullptr;
PFN_xrGetSystem n_xrGetSystem = nullptr;
PFN_xrGetSystemProperties n_xrGetSystemProperties = nullptr;
PFN_xrEnumerateInstanceExtensionProperties n_xrEnumExt = nullptr;
PFN_xrCreateSwapchain n_xrCreateSwapchain = nullptr;
PFN_xrDestroySwapchain n_xrDestroySwapchain = nullptr;
PFN_xrEnumerateSwapchainFormats n_xrEnumerateSwapchainFormats = nullptr;
PFN_xrEnumerateSwapchainImages n_xrEnumerateSwapchainImages = nullptr;
PFN_xrAcquireSwapchainImage n_xrAcquireSwapchainImage = nullptr;
PFN_xrWaitSwapchainImage n_xrWaitSwapchainImage = nullptr;
PFN_xrReleaseSwapchainImage n_xrReleaseSwapchainImage = nullptr;
PFN_xrStringToPath n_xrStringToPath = nullptr;
PFN_xrPathToString n_xrPathToString = nullptr;
PFN_xrCreateActionSet n_xrCreateActionSet = nullptr;
PFN_xrDestroyActionSet n_xrDestroyActionSet = nullptr;
PFN_xrCreateAction n_xrCreateAction = nullptr;
PFN_xrSuggestInteractionProfileBindings n_xrSuggestBindings = nullptr;
PFN_xrAttachSessionActionSets n_xrAttachActionSets = nullptr;
PFN_xrSyncActions n_xrSyncActions = nullptr;
PFN_xrGetCurrentInteractionProfile n_xrGetCurProfile = nullptr;
PFN_xrEnumerateBoundSourcesForAction n_xrEnumBound = nullptr;
PFN_xrCreateActionSpace n_xrCreateActionSpace = nullptr;
PFN_xrGetActionStateFloat n_xrGetActionStateFloat = nullptr;
PFN_xrGetActionStateBoolean n_xrGetActionStateBoolean = nullptr;

SOCKET g_sock = INVALID_SOCKET;
// Команды от Python (UDP 127.0.0.1:4411, 8 байт): цвет и заполнение маркера.
// magic 0x4B4D3249, base: 0 зелёный (обычный), 1 жёлтый (нужна калибровка), 2 красный (нужно обучение),
// frac 0..255: доля круга (по часовой от верха), закрашенная зелёным (прогресс калибровки/обучения).
// байты 6 и 7 (необязательные): кольцо заполнения вокруг маркера левой/правой руки, 0 = нет кольца, 1..255 = доля
// задержки перед срабатыванием зоны (по часовой от верха).
// байт 8 (необязательный): диаметр маркера в мм (5..18; 18 = обычный размер), кольцо масштабируется так же; иначе 18.
// байт 13 (необязательный): вид маркера, 0 = диск (по умолчанию), 1 = кольцо с прозрачным центром (диаметры 4:3, сектор прогресса только по кольцу).
// байты 10-12 (необязательные): основной цвет RGB (вместо зелёного по умолчанию 80,255,60); им же закрашивается доля круга; 0,0,0 = не задан.
// Если команд нет дольше 5 с (Python остановлен), маркер возвращается к обычному зелёному.
constexpr uint16_t kCmdPort = 4411;
constexpr uint32_t kCmdMagic = 0x4B4D3249;
SOCKET g_cmd = INVALID_SOCKET;
uint8_t g_mkBase = 0, g_mkFrac = 0;
uint8_t g_mkRing[3] = {0, 0, 0};  // кольца задержки: левая рука, правая рука, точка взгляда
uint8_t g_mkMain[3] = {80, 255, 60};  // основной цвет маркера (команда байты 10-12)
float g_mkScale = 1.0f;
uint64_t g_mkCmdCount = 0;
uint32_t g_mkLogSig = 0xFFFFFFFFu;
uint8_t g_mkStyle = 0;  // вид маркера (команда байт 13): 0 диск, 1 кольцо с прозрачным центром (внешний:внутренний диаметр 4:3)

// --- отладочный показ зон (только для отладки): по кружку на зону, квад-слой в STAGE ---
// Команда Python (UDP 4411): magic 0x5A4E3249, байт N (число зон), N раз: x y z (float, STAGE, м), диаметр мм (байт), флаги (байт, 1 = жёлтое кольцо).
// Зоны показываются, пока пакеты приходят (последний не старше 1 с); пустой список скрывает их. Центр 6 мм и тонкое кольцо радиуса зоны.
// Размер зоны приходит диаметром в мм, округляется до 5 мм (5..120). Кольцо пунктирное. Атлас: колонка = диаметр, строка 0 = серое кольцо, строка 1 = жёлтое (тройка калибровки).
// Слоёв может не хватить (лимит рантайма): тогда число показанных зон уменьшается вдвое, пока кадр не примется.
constexpr uint32_t kZoneMagic = 0x5A4E3249;
constexpr int kZCell = 128;
constexpr int kZBuckets = 24;
constexpr int kZMax = 120;
struct ZoneItem {
    float x, y, z;
    uint8_t dmm, flags;  // диаметр зоны, мм
};
std::vector<ZoneItem> g_zones;
ULONGLONG g_zonesMs = 0;
size_t g_zCap = kZMax;  // сколько зон показывать (каждая зона - отдельный слой); при отказе рантайма уменьшается (см. xrEndFrame)
XrSwapchain g_zsc = XR_NULL_HANDLE;
std::vector<void*> g_ztex;
bool g_zReady = false;
ULONGLONG g_mkCmdMs = 0;
// Режим сна: пока программа IL-2 Contact не запущена, слой ничего не делает в кадре (не читает позы рук и голову, не шлёт пакеты,
// не пишет диагностику, не рисует), а только раз в kSleepPollMs проверяет сокет команд. Программа шлёт пакет раз в секунду
// (команда маркера, список зон или пакет «жива»); нет пакетов дольше kAwakeMs = сон, первый пакет = слой сразу просыпается.
// Если сокет команд не открылся (порт занят), слой не спит: иначе руки не дошли бы до программы.
constexpr uint32_t kAliveMagic = 0x4B4C4149;
constexpr ULONGLONG kAwakeMs = 3000;
constexpr ULONGLONG kSleepPollMs = 200;
ULONGLONG g_lastPktMs = 0;   // когда последний раз пришёл любой пакет от программы
bool g_asleep = false;
sockaddr_in g_dst{};
uint64_t g_frame = 0;
bool g_lastActive[2] = {false, false};
std::ofstream g_log;
size_t g_logBytes = 0;                    // записано в лог
constexpr size_t kLogMax = 256 * 1024;   // предел размера лога: дальше запись прекращается
std::string g_dir, g_exe;  // папка и имя exe (для диагностического CSV)
std::mutex g_mtx;

// --- лог -------------------------------------------------------------------
void openLog() {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_log.is_open()) return;
    // Папка лога: рядом со слоем (%ProgramData%\\IL2Contact). Если туда писать нельзя: %LOCALAPPDATA%\\IL2Contact, затем TEMP.
    char self[MAX_PATH] = {};
    HMODULE hm = nullptr;
    std::string dir;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&openLog), &hm) &&
        GetModuleFileNameA(hm, self, MAX_PATH)) {
        std::string d = self;
        size_t k = d.find_last_of('\\');
        if (k != std::string::npos) dir = d.substr(0, k);
    }
    auto fallback = [&]() {
        char base[MAX_PATH] = {};
        if (!GetEnvironmentVariableA("LOCALAPPDATA", base, MAX_PATH)) {
            if (!GetTempPathA(MAX_PATH, base)) return std::string();
        }
        std::string d = std::string(base) + "\\IL2Contact";
        CreateDirectoryA(d.c_str(), nullptr);
        return d;
    };
    if (dir.empty()) dir = fallback();
    if (dir.empty()) return;
    g_dir = dir;
    // Лог на каждый процесс отдельно: слой грузится во все OpenXR-приложения,
    // и общий файл перезатирался бы чужими процессами.
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    const char* name = strrchr(exe, '\\');
    name = name ? name + 1 : exe;
    g_exe = name;
    g_log.open(dir + "\\layer_" + name + ".log", std::ios::trunc);
    if (!g_log.is_open()) {  // нет прав на запись рядом со слоем
        dir = fallback();
        if (dir.empty()) return;
        g_dir = dir;
        g_log.open(dir + "\\layer_" + name + ".log", std::ios::trunc);
    }
}

void logf_(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (!g_log.is_open()) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[640];
    int n = snprintf(buf, sizeof buf, "%02d:%02d:%02d.%03d ", st.wHour, st.wMinute,
                     st.wSecond, st.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + n, sizeof buf - n, fmt, ap);
    va_end(ap);
    if (g_logBytes >= kLogMax) return;
    g_logBytes += strlen(buf) + 2;
    if (g_logBytes >= kLogMax) {
        g_log << buf << std::endl << "... лог достиг предела " << (kLogMax / 1024) << " КБ, дальше не пишется (до перезапуска игры)" << std::endl;
        return;
    }
    g_log << buf << std::endl;
}

// --- сеть ------------------------------------------------------------------
void netInit() {
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) {
        logf_("WSAStartup не удался");
        return;
    }
    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_sock == INVALID_SOCKET) {
        logf_("socket() не удался: %d", WSAGetLastError());
        return;
    }
    g_dst.sin_family = AF_INET;
    g_dst.sin_port = htons(kPort);
    inet_pton(AF_INET, "127.0.0.1", &g_dst.sin_addr);
    logf_("UDP -> 127.0.0.1:%u", (unsigned)kPort);

    g_cmd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_cmd != INVALID_SOCKET) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(kCmdPort);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        u_long nb = 1;
        if (bind(g_cmd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ioctlsocket(g_cmd, FIONBIO, &nb) != 0) {
            logf_("команды маркера: порт %u недоступен (%d), цвет маркера не меняется", (unsigned)kCmdPort,
                  WSAGetLastError());
            closesocket(g_cmd);
            g_cmd = INVALID_SOCKET;
        } else {
            logf_("команды маркера: UDP 127.0.0.1:%u", (unsigned)kCmdPort);
        }
    }
}

void netClose() {
    if (g_cmd != INVALID_SOCKET) {
        closesocket(g_cmd);
        g_cmd = INVALID_SOCKET;
    }
    if (g_sock != INVALID_SOCKET) {
        closesocket(g_sock);
        g_sock = INVALID_SOCKET;
        WSACleanup();
    }
}

// --- DirectX 12 (IL-2 Корея в режиме OpenXR работает на DirectX 12) -----------------------------------
// Изображения swapchain слоя заполняются копированием из upload-буфера командным списком на очереди игры (она передаётся в сессии).
// По спецификации XR_KHR_D3D12_enable цветное изображение при acquire находится в состоянии RENDER_TARGET и в нём же должно быть
// возвращено: переводим в COPY_DEST, копируем, переводим обратно. Ждать завершения на CPU не нужно (рантайм синхронизируется по той же очереди);
// ждём только перед повторным использованием своего аллокатора и буфера (кольцо из kUpSlots слотов).
ID3D12Device* g_dev12 = nullptr;
ID3D12CommandQueue* g_q12 = nullptr;
constexpr int kUpSlots = 3;
struct UpSlot {
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12Resource* buf = nullptr;
    UINT64 size = 0;
    UINT64 fence = 0;
};
UpSlot g_up[kUpSlots];
ID3D12GraphicsCommandList* g_cl12 = nullptr;
ID3D12Fence* g_fence12 = nullptr;
HANDLE g_fev12 = nullptr;
UINT64 g_fv12 = 0;
int g_upNext = 0;
bool g_dx12ok = false;

void dx12WaitFence(UINT64 v) {
    if (!g_fence12 || !g_fev12 || g_fence12->GetCompletedValue() >= v) return;
    if (SUCCEEDED(g_fence12->SetEventOnCompletion(v, g_fev12))) WaitForSingleObject(g_fev12, 2000);
}

void dx12Release() {
    if (g_dx12ok) dx12WaitFence(g_fv12);  // GPU закончил работу с нашими ресурсами
    for (auto& s : g_up) {
        if (s.buf) s.buf->Release();
        if (s.alloc) s.alloc->Release();
        s = UpSlot{};
    }
    if (g_cl12) g_cl12->Release();
    g_cl12 = nullptr;
    if (g_fence12) g_fence12->Release();
    g_fence12 = nullptr;
    if (g_fev12) CloseHandle(g_fev12);
    g_fev12 = nullptr;
    if (g_q12) g_q12->Release();
    g_q12 = nullptr;
    if (g_dev12) g_dev12->Release();
    g_dev12 = nullptr;
    g_fv12 = 0;
    g_upNext = 0;
    g_dx12ok = false;
}

bool dx12Init() {
    g_dx12ok = false;
    if (!g_dev12 || !g_q12) return false;
    D3D12_COMMAND_LIST_TYPE type = g_q12->GetDesc().Type;
    for (auto& s : g_up)
        if (FAILED(g_dev12->CreateCommandAllocator(type, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&s.alloc)))) {
            logf_("DX12: CreateCommandAllocator не удалось");
            return false;
        }
    if (FAILED(g_dev12->CreateCommandList(0, type, g_up[0].alloc, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&g_cl12)))) {
        logf_("DX12: CreateCommandList не удалось");
        return false;
    }
    g_cl12->Close();
    if (FAILED(g_dev12->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&g_fence12)))) {
        logf_("DX12: CreateFence не удалось");
        return false;
    }
    g_fev12 = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_dx12ok = (g_fev12 != nullptr);
    return g_dx12ok;
}

DXGI_FORMAT dx12TypedFormat(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        default: return f;
    }
}

// Копирует W x H пикселей (4 байта на пиксель) в подресурс 0 текстуры tex.
void dx12Upload(ID3D12Resource* tex, const uint8_t* px, UINT W, UINT H) {
    if (!g_dx12ok || !tex) return;
    D3D12_RESOURCE_DESC d = tex->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 rowSize = 0, total = 0;
    g_dev12->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &rowSize, &total);
    if (total == 0 || rows < H || fp.Footprint.Width < W) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            logf_("DX12: размер изображения swapchain (%ux%u) не подходит под %ux%u", (unsigned)fp.Footprint.Width, rows, W, H);
        }
        return;
    }
    UpSlot& s = g_up[g_upNext];
    g_upNext = (g_upNext + 1) % kUpSlots;
    dx12WaitFence(s.fence);  // свои предыдущие копии через этот слот завершены
    if (!s.buf || s.size < total) {
        if (s.buf) s.buf->Release();
        s.buf = nullptr;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g_dev12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                    __uuidof(ID3D12Resource), reinterpret_cast<void**>(&s.buf)))) {
            logf_("DX12: не создан upload-буфер (%llu байт)", (unsigned long long)total);
            s.buf = nullptr;
            s.size = 0;
            return;
        }
        s.size = total;
    }
    uint8_t* m = nullptr;
    D3D12_RANGE none{0, 0};
    if (FAILED(s.buf->Map(0, &none, reinterpret_cast<void**>(&m))) || !m) return;
    for (UINT y = 0; y < H; ++y) memcpy(m + fp.Offset + (size_t)y * fp.Footprint.RowPitch, px + (size_t)y * W * 4, (size_t)W * 4);
    s.buf->Unmap(0, nullptr);

    if (FAILED(s.alloc->Reset()) || FAILED(g_cl12->Reset(s.alloc, nullptr))) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = tex;
    b.Transition.Subresource = 0;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    g_cl12->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dl{};
    dl.pResource = tex;
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dl.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION sl{};
    sl.pResource = s.buf;
    sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint = fp;
    sl.PlacedFootprint.Footprint.Format = dx12TypedFormat(sl.PlacedFootprint.Footprint.Format);
    g_cl12->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    g_cl12->ResourceBarrier(1, &b);
    if (FAILED(g_cl12->Close())) return;
    ID3D12CommandList* lists[] = {g_cl12};
    g_q12->ExecuteCommandLists(1, lists);
    if (SUCCEEDED(g_q12->Signal(g_fence12, ++g_fv12))) s.fence = g_fv12;
}

bool gfxAvailable() { return g_dev != nullptr || g_dev12 != nullptr; }

// Записывает пиксели в изображение swapchain (DirectX 11: UpdateSubresource; DirectX 12: копирование на очереди игры).
void uploadTex(void* tex, const uint8_t* px, int W, int H) {
    if (g_dev12) dx12Upload(static_cast<ID3D12Resource*>(tex), px, (UINT)W, (UINT)H);
    else if (g_ctx && tex) g_ctx->UpdateSubresource(static_cast<ID3D11Texture2D*>(tex), 0, nullptr, px, W * 4, 0);
}

// Список текстур изображений swapchain (по API игры).
bool enumImages(XrSwapchain sc, std::vector<void*>& out) {
    out.clear();
    uint32_t cnt = 0;
    n_xrEnumerateSwapchainImages(sc, 0, &cnt, nullptr);
    if (cnt == 0) return false;
    if (g_dev12) {
        std::vector<XrSwapchainImageD3D12KHR> im(cnt);
        for (auto& x : im) x = XrSwapchainImageD3D12KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR};
        if (XR_FAILED(n_xrEnumerateSwapchainImages(sc, cnt, &cnt, reinterpret_cast<XrSwapchainImageBaseHeader*>(im.data())))) return false;
        for (auto& x : im) out.push_back(x.texture);
    } else {
        std::vector<XrSwapchainImageD3D11KHR> im(cnt);
        for (auto& x : im) x = XrSwapchainImageD3D11KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR};
        if (XR_FAILED(n_xrEnumerateSwapchainImages(sc, cnt, &cnt, reinterpret_cast<XrSwapchainImageBaseHeader*>(im.data())))) return false;
        for (auto& x : im) out.push_back(x.texture);
    }
    return !out.empty();
}

// --- сессия ----------------------------------------------------------------
void ctlTeardown() {
    for (int h = 0; h < 2; ++h) {
        if (g_cSpace[h] != XR_NULL_HANDLE && n_xrDestroySpace) n_xrDestroySpace(g_cSpace[h]);
        g_cSpace[h] = XR_NULL_HANDLE;
        g_ctlIn[h] = CtlIn{};
        g_ctlOut[h] = CtlHand{};
    }
    g_cAttached = false;
}

void teardownSession() {
    ctlTeardown();
    g_markerReady = false;
    g_zReady = false;
    if (g_zsc != XR_NULL_HANDLE && n_xrDestroySwapchain) n_xrDestroySwapchain(g_zsc);
    g_zsc = XR_NULL_HANDLE;
    g_ztex.clear();
    g_zones.clear();
    if (g_msc != XR_NULL_HANDLE && n_xrDestroySwapchain) n_xrDestroySwapchain(g_msc);
    g_msc = XR_NULL_HANDLE;
    g_mtex.clear();
    dx12Release();
    if (g_ctx) {
        g_ctx->Release();
        g_ctx = nullptr;
    }
    if (g_dev) {
        g_dev->Release();
        g_dev = nullptr;
    }
    for (auto& h : g_ht) {
        if (h != XR_NULL_HANDLE && n_xrDestroyHandTrackerEXT) n_xrDestroyHandTrackerEXT(h);
        h = XR_NULL_HANDLE;
    }
    if (g_stage != XR_NULL_HANDLE && n_xrDestroySpace) n_xrDestroySpace(g_stage);
    if (g_view != XR_NULL_HANDLE && n_xrDestroySpace) n_xrDestroySpace(g_view);
    g_stage = g_view = XR_NULL_HANDLE;
    g_session = XR_NULL_HANDLE;
}

// --- отладочные зоны: swapchain-атлас ---
void zonesInit(XrSession s) {
    g_zReady = false;
    XrSwapchainCreateInfo sci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sci.format = g_mfmt;
    sci.sampleCount = 1;
    sci.width = kZBuckets * kZCell;
    sci.height = 3 * kZCell;  // строки: серое кольцо, жёлтое кольцо, точка 5 мм (зафиксированная точка при привязке)
    sci.faceCount = 1;
    sci.arraySize = 1;
    sci.mipCount = 1;
    XrResult r = n_xrCreateSwapchain(s, &sci, &g_zsc);
    if (XR_FAILED(r)) {
        logf_("зоны: xrCreateSwapchain вернул %d", (int)r);
        g_zsc = XR_NULL_HANDLE;
        return;
    }
    if (!enumImages(g_zsc, g_ztex)) {
        logf_("зоны: не получены изображения swapchain");
        n_xrDestroySwapchain(g_zsc);
        g_zsc = XR_NULL_HANDLE;
        return;
    }
    g_zReady = true;
    logf_("зоны (отладка): готовы (изображений %u)", (unsigned)g_ztex.size());
}

float zoneSide(int bucket) { return (bucket + 1) * 0.005f + 0.006f; }  // диаметр зоны + поля 3 мм с каждой стороны

// Рисует атлас зон в очередное изображение swapchain (содержимое постоянное).
bool zonesDraw() {
    static std::vector<uint8_t> px;
    static bool built = false;
    const int W = kZBuckets * kZCell, H = 3 * kZCell;
    if (!built) {
        px.assign((size_t)W * H * 4, 0);
        const float c0 = (kZCell - 1) * 0.5f;
        for (int row = 0; row < 3; ++row)
            for (int b = 0; b < kZBuckets; ++b) {
                float rM = (b + 1) * 0.0025f;  // радиус кольца = половина диаметра
                float ppm = kZCell / zoneSide(b);  // пикселей на метр
                float dotR = (row == 2 ? 0.0025f : 0.003f) * ppm, ringR = rM * ppm, ringH = std::max(0.000375f * ppm, 0.6f);  // кольцо вдвое тоньше прежнего
                float circ = 6.2832f * rM;
                int nDash = std::max(8, (int)std::lround(circ / 0.005f));  // штрих + промежуток ~ 5 мм
                for (int y = 0; y < kZCell; ++y)
                    for (int x = 0; x < kZCell; ++x) {
                        float dx = x - c0, dy = y - c0;
                        float d = std::sqrt(dx * dx + dy * dy);
                        float aDot = std::min(1.f, std::max(0.f, dotR + 0.5f - d));
                        float aRing = std::min(1.f, std::max(0.f, ringH + 0.5f - std::fabs(d - ringR)));
                        float ph = std::atan2(dy, dx) / 6.2832f * nDash;  // пунктир: штрих занимает 60% периода
                        ph -= std::floor(ph);
                        if (ph > 0.6f || row == 2) aRing = 0.f;  // строка 2: только точка
                        uint8_t cr = 215, cg = 215, cb = 215;  // светло-серый
                        if (row == 2) { cr = 80; cg = 230; cb = 110; }  // зафиксированная точка: ярко-зелёная
                        uint8_t rr = row ? 255 : 215, rg = row ? 220 : 215, rb = row ? 0 : 215;  // кольцо: серое или жёлтое
                        float a = std::max(aDot, aRing);
                        if (a <= 0.f) continue;
                        bool ring = aRing >= aDot;
                        uint8_t R = ring ? rr : cr, G = ring ? rg : cg, B = ring ? rb : cb;
                        uint8_t* o = &px[(((size_t)row * kZCell + y) * W + b * kZCell + x) * 4];
                        o[0] = g_mbgra ? B : R;
                        o[1] = G;
                        o[2] = g_mbgra ? R : B;
                        o[3] = (uint8_t)(a * 255.f);
                    }
            }
        built = true;
    }
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(n_xrAcquireSwapchainImage(g_zsc, &ai, &idx))) return false;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    XrResult r = n_xrWaitSwapchainImage(g_zsc, &wi);
    if (XR_SUCCEEDED(r) && idx < g_ztex.size()) uploadTex(g_ztex[idx], px.data(), W, H);
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    n_xrReleaseSwapchainImage(g_zsc, &ri);
    return XR_SUCCEEDED(r);
}

// --- маркер: инициализация и отрисовка -------------------------------------------
// Маркер рисуется только в процессе игры (Il-2.exe: Великие сражения; IL2Series.exe: Корея) (слой грузится во все OpenXR-приложения; в остальных ничего не рисуем).
bool isIl2Process() {
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    const char* name = strrchr(exe, '\\');
    name = name ? name + 1 : exe;
    return _stricmp(name, "Il-2.exe") == 0 || _stricmp(name, "IL2Series.exe") == 0;
}

void markerInit(XrSession s) {
    g_markerReady = false;
    if (!isIl2Process()) {
        logf_("маркер выключен: процесс %s не Il-2.exe и не IL2Series.exe", g_exe.c_str());
        return;
    }
    char env[8] = {};
    if (GetEnvironmentVariableA("IL2CONTACT_MARKER", env, sizeof env) && env[0] == '0') {
        logf_("маркер выключен переменной IL2CONTACT_MARKER=0");
        return;
    }
    if (!gfxAvailable() || !n_xrCreateSwapchain || !n_xrEnumerateSwapchainFormats ||
        !n_xrEnumerateSwapchainImages || !n_xrAcquireSwapchainImage || !n_xrWaitSwapchainImage ||
        !n_xrReleaseSwapchainImage) {
        logf_("маркер недоступен: нет D3D11/D3D12-устройства сессии (графический API игры не DirectX 11 и не DirectX 12?) или функций swapchain");
        return;
    }
    uint32_t n = 0;
    n_xrEnumerateSwapchainFormats(s, 0, &n, nullptr);
    std::vector<int64_t> fmts(n);
    if (n == 0 || XR_FAILED(n_xrEnumerateSwapchainFormats(s, n, &n, fmts.data()))) {
        logf_("маркер: не получен список форматов swapchain");
        return;
    }
    const int64_t pref[4] = {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
                             DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM};
    g_mfmt = 0;
    for (int64_t p : pref) {
        for (int64_t f : fmts)
            if (f == p) {
                g_mfmt = p;
                break;
            }
        if (g_mfmt) break;
    }
    if (!g_mfmt) {
        logf_("маркер: подходящий формат swapchain не найден");
        return;
    }
    g_mbgra = (g_mfmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || g_mfmt == DXGI_FORMAT_B8G8R8A8_UNORM);

    XrSwapchainCreateInfo sci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sci.format = g_mfmt;
    sci.sampleCount = 1;
    sci.width = 3 * kMarkerPx;
    sci.height = kMarkerPx;
    sci.faceCount = 1;
    sci.arraySize = 1;
    sci.mipCount = 1;
    XrResult r = n_xrCreateSwapchain(s, &sci, &g_msc);
    if (XR_FAILED(r)) {
        logf_("маркер: xrCreateSwapchain вернул %d", (int)r);
        g_msc = XR_NULL_HANDLE;
        return;
    }
    if (!enumImages(g_msc, g_mtex)) {
        logf_("маркер: не получены изображения swapchain");
        n_xrDestroySwapchain(g_msc);
        g_msc = XR_NULL_HANDLE;
        return;
    }
    if (g_dev12) {
        g_markerReady = dx12Init();
    } else {
        g_dev->GetImmediateContext(&g_ctx);
        g_markerReady = (g_ctx != nullptr);
    }
    logf_("маркер: %s (графический API: DirectX %d, формат DXGI %lld, изображений %u)", g_markerReady ? "готов" : "НЕ готов", g_dev12 ? 12 : 11,
          (long long)g_mfmt, (unsigned)g_mtex.size());
    zonesInit(s);
}

// Рисует точку в очередное изображение swapchain. Содержимое одно и то же каждый кадр.
void pollCmd() {
    if (g_cmd != INVALID_SOCKET) {
        uint8_t buf[2000];  // команда маркера до 12 байт; список зон до 5 + 120*14 байт
        for (int i = 0; i < 16; ++i) {  // забираем все накопившиеся команды, действует последняя
            int n = recv(g_cmd, reinterpret_cast<char*>(buf), sizeof buf, 0);
            if (n < 4) break;
            g_lastPktMs = GetTickCount64();
            uint32_t m;
            memcpy(&m, buf, 4);
            if (m == kAliveMagic) continue;   // «программа жива»: только будит слой
            if (n < 5) continue;
            if (m == kZoneMagic) {  // список зон (отладка)
                int cnt = std::min<int>(buf[4], kZMax);
                if (n >= 5 + cnt * 14) {
                    g_zones.resize(cnt);
                    for (int k = 0; k < cnt; ++k) {
                        const uint8_t* p = buf + 5 + k * 14;
                        memcpy(&g_zones[k].x, p, 4);
                        memcpy(&g_zones[k].y, p + 4, 4);
                        memcpy(&g_zones[k].z, p + 8, 4);
                        g_zones[k].dmm = p[12];
                        g_zones[k].flags = p[13];
                    }
                    g_zonesMs = GetTickCount64();
                }
                continue;
            }
            if (n < 6 || m != kCmdMagic) continue;
            g_mkBase = buf[4] <= 3 ? buf[4] : 0;
            g_mkFrac = buf[5];
            g_mkRing[0] = n >= 8 ? buf[6] : 0;
            g_mkRing[1] = n >= 8 ? buf[7] : 0;
            g_mkRing[2] = n >= 17 ? buf[16] : 0;  // кольцо точки взгляда (слой 2.7.0)
            g_mkScale = (n >= 9 && buf[8] >= 5 && buf[8] <= 18) ? buf[8] / 18.0f : 1.0f;
            if (n >= 12 && (buf[9] | buf[10] | buf[11]) != 0) {
                g_mkMain[0] = buf[9];
                g_mkMain[1] = buf[10];
                g_mkMain[2] = buf[11];
            }
            g_mkStyle = (n >= 13 && buf[12] == 1) ? 1 : 0;
            if (n >= 16) {  // ввод: режим (0 руки, 1 контроллеры), ведущий контроллер (0 левый, 1 правый, 2 оба), смещение края контроллера, мм
                g_ctlMode = buf[13] <= 2 ? buf[13] : 0;
                g_ctlHand = (buf[14] <= 2 || buf[14] == 255) ? buf[14] : 2;  // 255 = контроллеры лежат: маркера нет
                g_ctlTipM = std::min<int>(buf[15], 250) / 1000.0f;
            }
            g_mkCmdMs = GetTickCount64();
            ++g_mkCmdCount;
            uint32_t sig = (uint32_t)g_mkStyle | ((uint32_t)buf[8] << 8) | ((uint32_t)g_mkMain[1] << 16) | ((uint32_t)(n >= 16 ? buf[13] : 9) << 24);
            if (sig != g_mkLogSig) {
                g_mkLogSig = sig;
                logf_("команда маркера: размер %u мм, вид %s, цвет %u,%u,%u, байт режима ввода %u (пакетов принято %llu, длина %d)", (unsigned)buf[8],
                      g_mkStyle ? "кольцо" : "диск", (unsigned)g_mkMain[0], (unsigned)g_mkMain[1], (unsigned)g_mkMain[2], (unsigned)(n >= 16 ? buf[13] : 9),
                      (unsigned long long)g_mkCmdCount, n);
            }
        }
    }
    if (g_mkBase != 0 || g_mkFrac != 0 || g_mkRing[0] != 0 || g_mkRing[1] != 0 || g_mkRing[2] != 0) {
        if (GetTickCount64() - g_mkCmdMs > 5000) {
            g_mkBase = 0;
            g_mkFrac = 0;
            g_mkRing[0] = g_mkRing[1] = g_mkRing[2] = 0;
        }
    }
}

bool markerDraw() {
    static uint8_t px[3 * kMarkerPx * kMarkerPx * 4];
    static uint64_t cachedKey = ~0ull;
    static uint8_t cachedGRing = 255;
    pollCmd();
    uint64_t key = ((uint64_t)g_mkStyle << 56) | ((uint64_t)g_mkMain[0] << 48) | ((uint64_t)g_mkMain[1] << 40) | ((uint64_t)g_mkMain[2] << 32) | ((uint64_t)g_mkBase << 24) | ((uint64_t)g_mkFrac << 16) | ((uint64_t)g_mkRing[0] << 8) | g_mkRing[1];
    if (key != cachedKey || g_mkRing[2] != cachedGRing) {
        // основной цвет по состоянию; доля круга по часовой от верха закрашена зелёным (всегда стандартным, не MARKER_COLOR);
        // снаружи диска кольцо задержки: тусклая дорожка и яркая заполненная часть по часовой от верха
        static const uint8_t kCol[4][3] = {{80, 255, 60}, {255, 220, 0}, {255, 40, 30}, {204, 204, 204}};  // зелёный, жёлтый, красный, серый (коррекция)
        uint8_t kMain[3] = {g_mkMain[0], g_mkMain[1], g_mkMain[2]};
        const uint8_t* base = g_mkBase == 0 ? kMain : kCol[g_mkBase];
        const float c0 = (kMarkerPx - 1) * 0.5f;
        for (int hand = 0; hand < 3; ++hand) {  // 2 = точка взгляда: основной цвет, без кольца и сектора
            const bool gz = hand == 2;
            float ring = g_mkRing[hand] / 255.0f;
            for (int y = 0; y < kMarkerPx; ++y)
                for (int x = 0; x < kMarkerPx; ++x) {
                    float dx = x - c0, dy = y - c0;
                    float d = std::sqrt(dx * dx + dy * dy);
                    float a = d <= 22.f ? 1.f : (d <= 28.f ? (28.f - d) / 6.f : 0.f);
                    if (g_mkStyle == 1)  // кольцо: внешний радиус 28, внутренний 21 (4:3), центр прозрачный
                        a = d >= 28.f ? 0.f : (d >= 27.f ? 28.f - d : (d <= 20.f ? 0.f : (d < 21.f ? d - 20.f : 1.f)));
                    float ang = std::atan2(dx, -dy);  // 0 = верх, по часовой
                    if (ang < 0) ang += 6.2831853f;
                    float turn = ang / 6.2831853f;
                    bool sector = !gz && g_mkBase != 0 && turn < g_mkFrac / 255.0f;
                    const uint8_t* c = sector ? kCol[0] : (gz ? kMain : base);  // сектор прогресса всегда зелёный
                    bool whiteDot = d < 7.f && g_mkStyle == 0;  // у кольца центр прозрачный, белой точки нет
                    uint8_t r = whiteDot ? 255 : c[0], g = whiteDot ? 255 : c[1], b = whiteDot ? 255 : c[2];
                    if (ring > 0.f && d >= 34.f && d <= 42.f) {
                        float edge = std::min(d - 34.f, 42.f - d);  // мягкие края кольца
                        float k = edge >= 1.f ? 1.f : (edge < 0.f ? 0.f : edge);
                        bool on = turn < ring;
                        r = 255; g = on ? 255 : 200; b = on ? 255 : 200;
                        a = k * (on ? 1.f : 0.35f);
                    }
                    uint8_t* o = &px[(y * 3 * kMarkerPx + hand * kMarkerPx + x) * 4];
                    if ((uint8_t)(a * 255.f) == 0) r = g = b = 0;  // у полностью прозрачных пикселей цвет 0: иначе на краю квада при фильтрации проступает тонкая цветная полоска
                    o[0] = g_mbgra ? b : r;
                    o[1] = g;
                    o[2] = g_mbgra ? r : b;
                    o[3] = (uint8_t)(a * 255.f);
                }
        }
        cachedKey = key;
        cachedGRing = g_mkRing[2];
    }
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(n_xrAcquireSwapchainImage(g_msc, &ai, &idx))) return false;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    XrResult r = n_xrWaitSwapchainImage(g_msc, &wi);
    if (XR_SUCCEEDED(r) && idx < g_mtex.size()) uploadTex(g_mtex[idx], px, 3 * kMarkerPx, kMarkerPx);
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    n_xrReleaseSwapchainImage(g_msc, &ri);
    return XR_SUCCEEDED(r);
}

// Диагностика: что за рантайм и заявляет ли он поддержку трекинга рук.
void logRuntimeInfo() {
    if (n_xrGetInstanceProperties) {
        XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
        if (XR_SUCCEEDED(n_xrGetInstanceProperties(g_inst, &ip)))
            logf_("рантайм: %s v%u.%u.%u", ip.runtimeName,
                  (unsigned)XR_VERSION_MAJOR(ip.runtimeVersion),
                  (unsigned)XR_VERSION_MINOR(ip.runtimeVersion),
                  (unsigned)XR_VERSION_PATCH(ip.runtimeVersion));
    }
    if (n_xrGetSystem && n_xrGetSystemProperties) {
        XrSystemGetInfo gi{XR_TYPE_SYSTEM_GET_INFO};
        gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        XrSystemId sid = XR_NULL_SYSTEM_ID;
        XrResult r = n_xrGetSystem(g_inst, &gi, &sid);
        if (XR_SUCCEEDED(r)) {
            XrSystemHandTrackingPropertiesEXT ht{XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
            XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
            sp.next = &ht;
            r = n_xrGetSystemProperties(g_inst, sid, &sp);
            if (XR_SUCCEEDED(r))
                logf_("система: %s, supportsHandTracking=%d", sp.systemName,
                      (int)ht.supportsHandTracking);
            else
                logf_("xrGetSystemProperties: %d", (int)r);
        } else {
            logf_("xrGetSystem: %d", (int)r);
        }
    }
    if (n_xrEnumExt) {
        uint32_t n = 0;
        if (XR_SUCCEEDED(n_xrEnumExt(nullptr, 0, &n, nullptr)) && n) {
            std::vector<XrExtensionProperties> v(n);
            for (auto& e : v) e = XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES};
            if (XR_SUCCEEDED(n_xrEnumExt(nullptr, n, &n, v.data()))) {
                logf_("расширений рантайма: %u; связанные с руками:", n);
                for (auto& e : v)
                    if (strstr(e.extensionName, "hand") || strstr(e.extensionName, "HAND"))
                        logf_("  %s", e.extensionName);
            }
        } else {
            logf_("список расширений рантайма недоступен");
        }
    }
}

void setupSession(XrSession s) {
    g_session = s;
    logRuntimeInfo();
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.poseInReferenceSpace = {{0, 0, 0, 1}, {0, 0, 0}};

    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    XrResult r = n_xrCreateReferenceSpace(s, &rs, &g_stage);
    if (XR_FAILED(r)) {
        logf_("STAGE недоступен (%d), пробую LOCAL", (int)r);
        rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        r = n_xrCreateReferenceSpace(s, &rs, &g_stage);
    } else {
        logf_("базовое пространство: STAGE");
    }
    if (XR_FAILED(r)) {
        logf_("не удалось создать базовое пространство: %d", (int)r);
        g_session = XR_NULL_HANDLE;
        return;
    }
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    r = n_xrCreateReferenceSpace(s, &rs, &g_view);
    if (XR_FAILED(r)) logf_("VIEW-пространство не создано: %d (голова не пишется)", (int)r);

    for (int i = 0; i < 2 && g_handExt; ++i) {
        XrHandTrackerCreateInfoEXT ci{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
        ci.hand = i == 0 ? XR_HAND_LEFT_EXT : XR_HAND_RIGHT_EXT;
        ci.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
        r = n_xrCreateHandTrackerEXT(s, &ci, &g_ht[i]);
        logf_("hand tracker %s: результат %d", i == 0 ? "LEFT" : "RIGHT", (int)r);
        if (XR_FAILED(r)) g_ht[i] = XR_NULL_HANDLE;
    }
    markerInit(s);
}

// --- диагностика (пункты 2 и 4 плана): CSV по кадрам --------------------------
// Включается файлом %LOCALAPPDATA%\IL2Contact\diag.on (пустой файл; проверяется раз в ~1 с,
// можно включать и выключать, не перезапуская игру). Файл: diag_<exe>.csv.
// Что пишем: голова в STAGE, позы глаз в STAGE (отсюда расстояние между глазами = масштаб мира
// на уровне нашего слоя), кончики указательных, клавиша NUM5, и то, что получает ПРИЛОЖЕНИЕ
// от xrLocateViews (поза левого вида в его пространстве и расстояние между видами).
struct AppViews {
    bool ok = false;
    XrPosef pose{{0, 0, 0, 1}, {0, 0, 0}};
    float ipd = 0;
};
AppViews g_app;
XrSpace g_lastAppSpace = XR_NULL_HANDLE;
std::ofstream g_diag;
bool g_diagOn = false;

void diagPoll() {
    if (g_dir.empty()) return;
    DWORD a = GetFileAttributesA((g_dir + "\\diag.on").c_str());
    bool want = a != INVALID_FILE_ATTRIBUTES;
    if (want && !g_diagOn) {
        g_diag.open(g_dir + "\\diag_" + g_exe + ".csv", std::ios::trunc);
        if (g_diag.is_open()) {
            g_diag << "t_ms,frame,num5,hv,hx,hy,hz,hqx,hqy,hqz,hqw,ev,e0x,e0y,e0z,e1x,e1y,e1z,"
                      "lt,lx,ly,lz,rt,rx,ry,rz,mkL,mkR,av,a0x,a0y,a0z,a0qx,a0qy,a0qz,a0qw,aipd\n";
            g_diagOn = true;
            logf_("диагностика: CSV включён");
        }
    } else if (!want && g_diagOn) {
        g_diag.close();
        g_diagOn = false;
        logf_("диагностика: CSV выключен");
    }
}

void diagWrite(const Pkt& p) {
    if (p.frame % 90 == 1) diagPoll();
    if (!g_diagOn) return;
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    int ev = 0;
    if (n_xrLocateViews) {
        XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
        li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        li.displayTime = p.xrTime;
        li.space = g_stage;
        XrViewState vs{XR_TYPE_VIEW_STATE};
        uint32_t n = 0;
        if (XR_SUCCEEDED(n_xrLocateViews(g_session, &li, &vs, 2, &n, views)) && n >= 2 &&
            (vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT))
            ev = 1;
    }
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    double ms = 1000.0 * (double)c.QuadPart / (double)f.QuadPart;
    int num5 = ((GetAsyncKeyState(VK_NUMPAD5) | GetAsyncKeyState(VK_CLEAR)) & 0x8000) ? 1 : 0;
    char b[900];
    const float* t0 = p.hand[0].j[2];
    const float* t1 = p.hand[1].j[2];
    int n = snprintf(
        b, sizeof b,
        "%.2f,%llu,%d,%u,%.4f,%.4f,%.4f,%.5f,%.5f,%.5f,%.5f,%d,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,"
        "%u,%.4f,%.4f,%.4f,%u,%.4f,%.4f,%.4f,%d,%d,%d,%.4f,%.4f,%.4f,%.5f,%.5f,%.5f,%.5f,%.4f\n",
        ms, (unsigned long long)p.frame, num5, p.headValid, p.head[0], p.head[1], p.head[2],
        p.head[3], p.head[4], p.head[5], p.head[6], ev, views[0].pose.position.x,
        views[0].pose.position.y, views[0].pose.position.z, views[1].pose.position.x,
        views[1].pose.position.y, views[1].pose.position.z, p.hand[0].active, t0[0], t0[1], t0[2],
        p.hand[1].active, t1[0], t1[1], t1[2], g_mk[0].show ? 1 : 0, g_mk[1].show ? 1 : 0,
        g_app.ok ? 1 : 0, g_app.pose.position.x, g_app.pose.position.y, g_app.pose.position.z,
        g_app.pose.orientation.x, g_app.pose.orientation.y, g_app.pose.orientation.z,
        g_app.pose.orientation.w, g_app.ipd);
    if (n > 0) g_diag.write(b, n);
    if (p.frame % 90 == 0) g_diag.flush();
}

// --- захват и отправка -----------------------------------------------------
void capture(XrTime t) {
    Pkt p{};
    p.magic = kMagic;
    p.version = kVersion;
    p.frame = ++g_frame;
    p.xrTime = t;

    g_headOk = false;
    if (g_view != XR_NULL_HANDLE) {
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        const XrSpaceLocationFlags need =
            XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
        if (XR_SUCCEEDED(n_xrLocateSpace(g_view, g_stage, t, &loc)) &&
            (loc.locationFlags & need) == need) {
            p.headValid = 1;
            g_headOk = true;
            g_headQ = loc.pose.orientation;
            g_headP = loc.pose.position;
            p.head[0] = loc.pose.position.x;
            p.head[1] = loc.pose.position.y;
            p.head[2] = loc.pose.position.z;
            p.head[3] = loc.pose.orientation.x;
            p.head[4] = loc.pose.orientation.y;
            p.head[5] = loc.pose.orientation.z;
            p.head[6] = loc.pose.orientation.w;
        }
    }

    // контроллеры: поза aim + состояние кнопок (после xrSyncActions игры), край = смещение вперёд по оси -Z
    // игра может не вызывать xrSyncActions каждый кадр: тогда синхронизируем свой набор действий сами
    if (g_cAttached && g_cSet != XR_NULL_HANDLE && g_session != XR_NULL_HANDLE && n_xrSyncActions && g_ctlSyncFrame + 1 < g_frame) {
        XrActiveActionSet one{g_cSet, XR_NULL_PATH};
        XrActionsSyncInfo si2{XR_TYPE_ACTIONS_SYNC_INFO};
        si2.countActiveActionSets = 1;
        si2.activeActionSets = &one;
        XrResult rs = n_xrSyncActions(g_session, &si2);
        if (g_ctlOwnSyncs++ == 0) logf_("контроллеры: игра не вызывает xrSyncActions каждый кадр (вызовов игры: %llu), слой синхронизирует сам (результат %d)", (unsigned long long)g_ctlGameSyncs, (int)rs);
        if (XR_SUCCEEDED(rs)) ctlReadStates(g_session);
    }
    CtlPkt cp{};
    cp.magic = kCtlMagic;
    cp.version = 1;
    cp.frame = g_frame;
    if (g_cAttached) {
        for (int h = 0; h < 2; ++h) {
            g_ctlOut[h] = CtlHand{};
            if (g_cSpace[h] == XR_NULL_HANDLE) continue;
            XrSpaceLocation cl{XR_TYPE_SPACE_LOCATION};
            const XrSpaceLocationFlags need2 = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
            const XrSpaceLocationFlags needT = XR_SPACE_LOCATION_POSITION_TRACKED_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
            if (XR_FAILED(n_xrLocateSpace(g_cSpace[h], g_stage, t, &cl))) continue;
            if ((unsigned)cl.locationFlags != g_ctlFlags[h]) {
                g_ctlFlags[h] = (unsigned)cl.locationFlags;
                static int s_flagLogs = 0;
                if (s_flagLogs++ < 20)
                    logf_("контроллер %s: флаги позы 0x%X (valid %s, tracked %s)", h ? "правый" : "левый", (unsigned)cl.locationFlags,
                      (cl.locationFlags & need2) == need2 ? "да" : "нет", (cl.locationFlags & needT) == needT ? "да" : "нет");
            }
            if ((cl.locationFlags & need2) != need2) {  // tracked не требуем: у Virtual Desktop он мигает у контроллера в руке, маркер от этого пропадал
                // кратковременный срыв отслеживания (до 250 мс): держим последнюю точку, чтобы маркер не мигал
                if (g_ctlLastOk[h] && GetTickCount64() - g_ctlLastOk[h] < 250) {
                    g_ctlOut[h].active = 1;
                    g_ctlOut[h].tip[0] = g_ctlLastTip[h].x;
                    g_ctlOut[h].tip[1] = g_ctlLastTip[h].y;
                    g_ctlOut[h].tip[2] = g_ctlLastTip[h].z;
                    g_ctlOut[h].trigger = g_ctlIn[h].trig;
                    g_ctlOut[h].grip = g_ctlIn[h].grip;
                    g_ctlOut[h].buttons = g_ctlIn[h].prim ? 1u : 0u;
                }
                continue;
            }
            const XrQuaternionf& q = cl.pose.orientation;
            float L = g_ctlTipM;
            g_ctlOut[h].active = 1;
            g_ctlOut[h].tip[0] = cl.pose.position.x - L * 2.f * (q.x * q.z + q.w * q.y);
            g_ctlOut[h].tip[1] = cl.pose.position.y - L * 2.f * (q.y * q.z - q.w * q.x);
            g_ctlOut[h].tip[2] = cl.pose.position.z - L * (1.f - 2.f * (q.x * q.x + q.y * q.y));
            g_ctlLastTip[h] = {g_ctlOut[h].tip[0], g_ctlOut[h].tip[1], g_ctlOut[h].tip[2]};
            g_ctlLastOk[h] = GetTickCount64();
            g_ctlOut[h].trigger = g_ctlIn[h].trig;
            g_ctlOut[h].grip = g_ctlIn[h].grip;
            g_ctlOut[h].buttons = g_ctlIn[h].prim ? 1u : 0u;
        }
        cp.hand[0] = g_ctlOut[0];
        cp.hand[1] = g_ctlOut[1];
        for (int h = 0; h < 2; ++h) {
            bool a = g_ctlOut[h].active != 0;
            if (a != g_ctlLastActive[h]) {
                g_ctlLastActive[h] = a;
                logf_("контроллер %s: %s", h ? "правый" : "левый", a ? "отслеживается" : "нет позы");
            }
        }
    }

    // ведущий контроллер подставляется вместо руки h: кончик = край контроллера, жест «указывает» всегда
    auto ctlSlot = [&](int h) {
        bool ok = g_cAttached && g_ctlOut[h].active && (g_ctlHand == 2 || g_ctlHand == h);
        if (ok) {
            for (int k = 0; k < 8; ++k) memcpy(p.hand[h].j[k], g_ctlOut[h].tip, sizeof g_ctlOut[h].tip);
            p.hand[h].active = 1;
            g_mk[h].miss = 0;
            ++g_mk[h].activeFrames;
            if (g_mk[h].activeFrames > kWarmFrames) {
                g_mk[h].pointing = true;
                g_mk[h].pointMs = GetTickCount64();
                g_mk[h].show = true;
                g_mk[h].pos = {g_ctlOut[h].tip[0], g_ctlOut[h].tip[1], g_ctlOut[h].tip[2]};
            }
        } else if (++g_mk[h].miss > kMaxMiss) {
            g_mk[h].activeFrames = 0;
            g_mk[h].pointing = false;
        } else if (g_mk[h].activeFrames > kWarmFrames && GetTickCount64() - g_mk[h].pointMs < 120) {
            g_mk[h].show = true;
        }
    };
    for (int h = 0; h < 2; ++h) {
        g_mk[h].show = false;
        if (g_ctlMode == 1) {  // режим контроллеров: руки не читаем
            ctlSlot(h);
            continue;
        }
        if (g_ht[h] == XR_NULL_HANDLE) continue;
        XrHandJointsLocateInfoEXT li{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
        li.baseSpace = g_stage;
        li.time = t;
        XrHandJointLocationEXT jl[XR_HAND_JOINT_COUNT_EXT];
        XrHandJointLocationsEXT locs{XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
        locs.jointCount = XR_HAND_JOINT_COUNT_EXT;
        locs.jointLocations = jl;
        // Пропуск трекинга (рука на кадр-другой не определилась): прогрев и жест не сбрасываем, а маркер держим на прежнем месте
        // не дольше паузы 0,12 с; сброс только после kMaxMiss кадров подряд. Раньше любой пропуск обнулял прогрев (30 кадров = 0,33 с),
        // из-за чего при двух поднятых руках маркер хуже отслеживаемой руки появлялся с задержкой.
        auto lost = [&]() {
            if (++g_mk[h].miss > kMaxMiss) {
                g_mk[h].activeFrames = 0;
                g_mk[h].pointing = false;
            } else if (g_mk[h].activeFrames > kWarmFrames && GetTickCount64() - g_mk[h].pointMs < 120) {
                g_mk[h].show = true;
            }
        };
        if (XR_FAILED(n_xrLocateHandJointsEXT(g_ht[h], &li, &locs)) || !locs.isActive) {
            lost();
            continue;
        }

        bool ok = true;
        for (int k = 0; k < 8; ++k) {
            const auto& L = jl[kJoints[k]];
            if (!(L.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
                ok = false;
                break;
            }
            p.hand[h].j[k][0] = L.pose.position.x;
            p.hand[h].j[k][1] = L.pose.position.y;
            p.hand[h].j[k][2] = L.pose.position.z;
        }
        p.hand[h].active = ok ? 1 : 0;

        // Маркер: только если рука стабильно отслеживается (первые кадры после появления
        // неточны) и указательный вытянут при согнутых остальных (те же пороги, что в receiver.py).
        if (ok) {
            g_mk[h].miss = 0;
            ++g_mk[h].activeFrames;
        } else {
            lost();
        }
        if (ok && g_mk[h].activeFrames > kWarmFrames) {
            auto D = [&](int a, int b) {
                float dx = p.hand[h].j[a][0] - p.hand[h].j[b][0];
                float dy = p.hand[h].j[a][1] - p.hand[h].j[b][1];
                float dz = p.hand[h].j[a][2] - p.hand[h].j[b][2];
                return std::sqrt(dx * dx + dy * dy + dz * dz);
            };
            float di = D(2, 0), others = std::max({D(4, 0), D(5, 0), D(6, 0)});
            // Те же пороги, гистерезис и пауза, что в hands.py: иначе маркер мигал на границе порога, а зона при этом срабатывала.
            bool raw = g_mk[h].pointing ? (di > 0.105f && others < 0.115f) : (di > 0.12f && others < 0.10f);
            g_mk[h].pointing = raw;
            ULONGLONG nowP = GetTickCount64();
            if (raw) g_mk[h].pointMs = nowP;
            if (raw || nowP - g_mk[h].pointMs < 120) {  // короткий разрыв жеста (до 0,12 с) маркер не гасит
                g_mk[h].show = true;
                g_mk[h].pos = {p.hand[h].j[2][0], p.hand[h].j[2][1], p.hand[h].j[2][2]};
            }
        }
    }

    if (g_ctlMode == 2) {  // авто: контроллер, пока настоящих рук нет дольше 0,7 с; руки вернулись = снова руки
        ULONGLONG nowC = GetTickCount64();
        if (p.hand[0].active || p.hand[1].active) g_realHandMs = nowC;
        g_ctlSub = g_cAttached && nowC - g_realHandMs > 700 && (g_ctlOut[0].active || g_ctlOut[1].active);
        if (g_ctlSub)
            for (int h = 0; h < 2; ++h) ctlSlot(h);
    } else {
        g_ctlSub = g_ctlMode == 1;
    }
    cp.flags = g_ctlSub ? 1u : 0u;
    if ((int)g_ctlMode != g_ctlLogMode || (int)g_ctlHand != g_ctlLogHand || (int)g_ctlSub != g_ctlLogSub) {
        g_ctlLogMode = g_ctlMode;
        g_ctlLogHand = g_ctlHand;
        g_ctlLogSub = g_ctlSub;
        logf_("ввод слоя: режим %s, ведущий контроллер %s, смещение края %.0f мм, контроллер вместо руки: %s",
              g_ctlMode == 1 ? "контроллеры" : (g_ctlMode == 2 ? "авто" : "руки"),
              g_ctlHand == 0 ? "левый" : (g_ctlHand == 1 ? "правый" : (g_ctlHand == 2 ? "оба" : "нет (лежат)")), g_ctlTipM * 1000.0f, g_ctlSub ? "да" : "нет");
    }

    diagWrite(p);

    if (g_sock != INVALID_SOCKET) {
        sendto(g_sock, reinterpret_cast<const char*>(&p), sizeof p, 0,
               reinterpret_cast<const sockaddr*>(&g_dst), sizeof g_dst);
        if (g_cAttached)
            sendto(g_sock, reinterpret_cast<const char*>(&cp), sizeof cp, 0,
                   reinterpret_cast<const sockaddr*>(&g_dst), sizeof g_dst);
    }

    // лог: смена состояния рук + статус примерно раз в 2-3 секунды
    bool changed = false;
    for (int h = 0; h < 2; ++h) {
        bool a = p.hand[h].active != 0;
        if (a != g_lastActive[h]) {
            changed = true;
            g_lastActive[h] = a;
        }
    }
    static ULONGLONG s_lastFrameLog = 0;
    ULONGLONG nowMs = GetTickCount64();
    if ((changed && nowMs - s_lastFrameLog >= 2000) || g_frame % 1800 == 0) {  // не чаще раза в 2 с при смене состояния рук
        s_lastFrameLog = nowMs;
        logf_("кадр %llu голова:%d L:%u R:%u кончик указательного R=(%.3f %.3f %.3f)",
              (unsigned long long)g_frame, (int)p.headValid, p.hand[0].active, p.hand[1].active,
              p.hand[1].j[2][0], p.hand[1].j[2][1], p.hand[1].j[2][2]);
    }
}

// --- перехваченные функции -------------------------------------------------
XrResult XRAPI_CALL layer_xrCreateSession(XrInstance inst, const XrSessionCreateInfo* ci,
                                          XrSession* session) {
    // D3D11-устройство игры (нужно для маркера): берём из цепочки структур сессии.
    ID3D11Device* dev = nullptr;
    ID3D12Device* dev12 = nullptr;
    ID3D12CommandQueue* q12 = nullptr;
    for (auto* n = reinterpret_cast<const XrBaseInStructure*>(ci->next); n; n = n->next) {
        if (n->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR)
            dev = reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(n)->device;
        else if (n->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) {  // IL-2 Корея: OpenXR на DirectX 12
            dev12 = reinterpret_cast<const XrGraphicsBindingD3D12KHR*>(n)->device;
            q12 = reinterpret_cast<const XrGraphicsBindingD3D12KHR*>(n)->queue;
        }
    }
    XrResult r = n_xrCreateSession(inst, ci, session);
    if (XR_SUCCEEDED(r) && (g_handExt || g_cSet != XR_NULL_HANDLE) && g_session == XR_NULL_HANDLE) {  // без трекинга рук слой всё равно нужен: контроллеры
        if (dev) {
            dev->AddRef();
            g_dev = dev;
        } else if (dev12 && q12) {
            dev12->AddRef();
            q12->AddRef();
            g_dev12 = dev12;
            g_q12 = q12;
        }
        logf_("графический API сессии: %s", dev ? "DirectX 11" : (dev12 ? "DirectX 12" : "не DirectX 11/12 (маркер недоступен)"));
        logf_("xrCreateSession OK, настраиваю трекинг рук");
        setupSession(*session);
    }
    return r;
}

XrResult XRAPI_CALL layer_xrDestroySession(XrSession session) {
    if (session == g_session) {
        logf_("xrDestroySession");
        teardownSession();
    }
    return n_xrDestroySession(session);
}

XrResult XRAPI_CALL layer_xrEndFrame(XrSession session, const XrFrameEndInfo* info) {
    if (session != g_session || g_session == XR_NULL_HANDLE || !info)
        return n_xrEndFrame(session, info);

    ULONGLONG nowT = GetTickCount64();
    static ULONGLONG s_lastPoll = 0;
    if (g_cmd != INVALID_SOCKET && (!g_asleep || nowT - s_lastPoll >= kSleepPollMs)) {   // во сне сокет проверяется редко
        s_lastPoll = nowT;
        pollCmd();
    }
    bool awake = g_cmd == INVALID_SOCKET || (g_lastPktMs != 0 && nowT - g_lastPktMs < kAwakeMs);
    if (!awake) {
        if (!g_asleep) {
            g_asleep = true;
            g_headOk = false;
            g_mk[0].show = g_mk[1].show = false;
            g_zones.clear();
            g_mkBase = 0; g_mkFrac = 0; g_mkRing[0] = g_mkRing[1] = 0;
            logf_("программа IL-2 Contact не отвечает: слой спит (нет захвата рук, пакетов и маркеров)");
        }
        return n_xrEndFrame(session, info);
    }
    if (g_asleep) {
        g_asleep = false;
        logf_("программа IL-2 Contact на связи: слой работает");
    }

    capture(info->displayTime);
    if (g_cmd != INVALID_SOCKET) pollCmd();
    bool wantZ = g_zReady && g_headOk && g_cmd != INVALID_SOCKET && !g_zones.empty() && GetTickCount64() - g_zonesMs < 1000;
    const ZoneItem* gazeDot = nullptr;  // зона с флагом 4 = точка взгляда: рисуется маркером (вид, цвет и размер из настроек слоя), а не кружком зоны
    if (wantZ)
        for (const ZoneItem& z : g_zones)
            if (z.flags & 4) { gazeDot = &z; break; }
    bool wantMk = g_markerReady && g_markerEnabled && g_headOk && (g_mk[0].show || g_mk[1].show || gazeDot);
    if (!wantMk && !wantZ) return n_xrEndFrame(session, info);
    bool mkOk = wantMk && markerDraw();
    bool zOk = wantZ && zonesDraw();
    if (!mkOk && !zOk) return n_xrEndFrame(session, info);

    std::vector<XrCompositionLayerQuad> zq;  // зоны: под маркером
    if (zOk) {
        size_t n = std::min(g_zones.size(), g_zCap);  // Python шлёт самые важные первыми: впереди взгляда и ближе к голове
        for (size_t k = 0; k < n; ++k) {
            const ZoneItem& z = g_zones[k];
            if (z.flags & 4) continue;
            int b = std::min(kZBuckets - 1, std::max(0, (int)std::lround(z.dmm / 5.0) - 1));
            XrCompositionLayerQuad q{XR_TYPE_COMPOSITION_LAYER_QUAD};
            q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
            q.space = g_stage;
            q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            q.subImage.swapchain = g_zsc;
            q.subImage.imageRect.offset = {b * kZCell, (z.flags & 2) ? 2 * kZCell : ((z.flags & 1) ? kZCell : 0)};  // бит 1 - жёлтое кольцо, бит 2 - точка 5 мм
            q.subImage.imageRect.extent = {kZCell, kZCell};
            q.subImage.imageArrayIndex = 0;
            q.pose.orientation = g_headQ;
            q.pose.position = {z.x, z.y, z.z};
            q.size = {zoneSide(b), zoneSide(b)};  // физический размер зоны: с расстоянием уменьшается по перспективе
            zq.push_back(q);
        }
    }
    XrCompositionLayerQuad mq[3];
    int nq = 0;
    if (mkOk)
        for (int h = 0; h < 2; ++h) {
            if (!g_mk[h].show) continue;
            XrCompositionLayerQuad q{XR_TYPE_COMPOSITION_LAYER_QUAD};
            q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                           XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
            q.space = g_stage;
            q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            q.subImage.swapchain = g_msc;
            q.subImage.imageRect.offset = {h * kMarkerPx, 0};
            q.subImage.imageRect.extent = {kMarkerPx, kMarkerPx};
            q.subImage.imageArrayIndex = 0;
            q.pose.orientation = g_headQ;  // квад параллелен плоскости взгляда
            q.pose.position = g_mk[h].pos;
            q.size = {kMarkerSize * g_mkScale, kMarkerSize * g_mkScale};
            mq[nq++] = q;
        }
    XrCompositionLayerQuad gq{XR_TYPE_COMPOSITION_LAYER_QUAD};
    if (mkOk && gazeDot) {
        gq.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
        gq.space = g_stage;
        gq.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        gq.subImage.swapchain = g_msc;
        gq.subImage.imageRect.offset = {2 * kMarkerPx, 0};
        gq.subImage.imageRect.extent = {kMarkerPx, kMarkerPx};
        gq.subImage.imageArrayIndex = 0;
        gq.pose.orientation = g_headQ;
        gq.pose.position = {gazeDot->x, gazeDot->y, gazeDot->z};
        gq.size = {kMarkerSize * g_mkScale, kMarkerSize * g_mkScale};
        mq[nq++] = gq;
    }
    static bool first = true;
    if (first) {
        logf_("маркер/зоны: первый кадр с квад-слоем (слоёв игры %u, зон %u)", info->layerCount, (unsigned)zq.size());
        first = false;
    }
    XrResult r = XR_SUCCESS;
    for (int attempt = 0; attempt < 8; ++attempt) {
        std::vector<const XrCompositionLayerBaseHeader*> layers(info->layers, info->layers + info->layerCount);
        for (auto& q : zq) layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&q));
        for (int i = 0; i < nq; ++i) layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&mq[i]));
        XrFrameEndInfo mod = *info;
        mod.layerCount = (uint32_t)layers.size();
        mod.layers = layers.data();
        r = n_xrEndFrame(session, &mod);
        if (XR_SUCCEEDED(r)) return r;
        if (!zq.empty()) {  // слоёв слишком много или зоны не приняты: показываем вдвое меньше и повторяем
            g_zCap = std::max<size_t>(4, zq.size() * 3 / 4);  // постепенно: 120 -> 90 -> 67 ..., найти предел рантайма, не теряя лишнего
            zq.resize(std::min(g_zCap, zq.size()));
            logf_("зоны: xrEndFrame вернул %d, число показанных зон уменьшено до %u", (int)r, (unsigned)g_zCap);
            continue;
        }
        break;
    }
    if (nq > 0) {
        logf_("маркер: xrEndFrame с доп. слоем вернул %d, маркер отключён", (int)r);
        g_markerEnabled = false;
    }
    return r;
}

XrResult XRAPI_CALL layer_xrCreateReferenceSpace(XrSession session,
                                                 const XrReferenceSpaceCreateInfo* ci,
                                                 XrSpace* space) {
    XrResult r = n_xrCreateReferenceSpace(session, ci, space);
    static int s_rsLogs = 0;  // игра может создавать пространства постоянно: пишем только первые
    if (ci && s_rsLogs++ < 30)
        logf_("приложение: xrCreateReferenceSpace тип=%d поза=(%.3f %.3f %.3f | %.3f %.3f %.3f %.3f) -> %d",
              (int)ci->referenceSpaceType, ci->poseInReferenceSpace.position.x,
              ci->poseInReferenceSpace.position.y, ci->poseInReferenceSpace.position.z,
              ci->poseInReferenceSpace.orientation.x, ci->poseInReferenceSpace.orientation.y,
              ci->poseInReferenceSpace.orientation.z, ci->poseInReferenceSpace.orientation.w,
              (int)r);
    return r;
}

XrResult XRAPI_CALL layer_xrLocateViews(XrSession session, const XrViewLocateInfo* li,
                                        XrViewState* vs, uint32_t cap, uint32_t* out,
                                        XrView* views) {
    XrResult r = n_xrLocateViews(session, li, vs, cap, out, views);
    if (XR_SUCCEEDED(r) && session == g_session && li && vs && out && views && *out >= 2 &&
        (vs->viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT)) {
        g_app.ok = true;
        g_app.pose = views[0].pose;
        float dx = views[0].pose.position.x - views[1].pose.position.x;
        float dy = views[0].pose.position.y - views[1].pose.position.y;
        float dz = views[0].pose.position.z - views[1].pose.position.z;
        g_app.ipd = std::sqrt(dx * dx + dy * dy + dz * dz);
        static int s_lvLogs = 0;
        if (li->space != g_lastAppSpace) {
            g_lastAppSpace = li->space;
            if (s_lvLogs++ < 30) logf_("приложение: xrLocateViews в новом пространстве %p, расстояние между видами %.4f м",
                  (void*)li->space, g_app.ipd);
        }
    }
    return r;
}

// --- контроллеры: перехват привязок/attach/sync -------------------------------------------------
// Профили, к которым дописываем свои привязки: {профиль, путь курка, путь грипа (nullptr = нет), кнопка A/X левого, правого}.
struct CtlProfile {
    const char* name;
    const char* trig;
    const char* grip;
    const char* primL;
    const char* primR;
};
constexpr CtlProfile kCtlProfiles[] = {
    {"/interaction_profiles/oculus/touch_controller", "trigger/value", "squeeze/value", "x/click", "a/click"},
    {"/interaction_profiles/meta/touch_controller_plus", "trigger/value", "squeeze/value", "x/click", "a/click"},
    {"/interaction_profiles/meta/touch_pro_controller", "trigger/value", "squeeze/value", "x/click", "a/click"},
    {"/interaction_profiles/bytedance/pico4_controller", "trigger/value", "squeeze/value", "x/click", "a/click"},
    {"/interaction_profiles/bytedance/pico_neo3_controller", "trigger/value", "squeeze/value", "x/click", "a/click"},
    {"/interaction_profiles/valve/index_controller", "trigger/value", "squeeze/value", "a/click", "a/click"},
    {"/interaction_profiles/htc/vive_controller", "trigger/value", "squeeze/click", "menu/click", "menu/click"},
    {"/interaction_profiles/microsoft/motion_controller", "trigger/value", "squeeze/click", "menu/click", "menu/click"},
    {"/interaction_profiles/khr/simple_controller", "select/click", nullptr, "menu/click", "menu/click"},
};

std::string pathStr(XrPath p) {
    char b[256];
    uint32_t n = 0;
    if (n_xrPathToString && XR_SUCCEEDED(n_xrPathToString(g_inst, p, sizeof b, &n, b))) return b;
    return "";
}

// Наши действия создаются один раз вместе с инстансом (наборы действий не привязаны к сессии).
void ctlCreateActions() {
    if (!n_xrStringToPath || !n_xrCreateActionSet || !n_xrCreateAction || !n_xrSuggestBindings || !n_xrAttachActionSets ||
        !n_xrSyncActions || !n_xrCreateActionSpace || !n_xrGetActionStateFloat || !n_xrGetActionStateBoolean || !n_xrPathToString) {
        logf_("контроллеры: нужные функции OpenXR недоступны, режим контроллеров выключен");
        return;
    }
    if (XR_FAILED(n_xrStringToPath(g_inst, "/user/hand/left", &g_cHand[0])) || XR_FAILED(n_xrStringToPath(g_inst, "/user/hand/right", &g_cHand[1]))) return;
    XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy_s(si.actionSetName, "il2contact_ctl");
    strcpy_s(si.localizedActionSetName, "IL-2 Contact");
    si.priority = 0;
    XrResult r = n_xrCreateActionSet(g_inst, &si, &g_cSet);
    if (XR_FAILED(r)) {
        logf_("контроллеры: xrCreateActionSet не удался (%d)", (int)r);
        g_cSet = XR_NULL_HANDLE;
        return;
    }
    auto mk = [&](XrAction& out, const char* name, const char* loc, XrActionType type) {
        XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
        ai.actionType = type;
        strcpy_s(ai.actionName, name);
        strcpy_s(ai.localizedActionName, loc);
        ai.countSubactionPaths = 2;
        ai.subactionPaths = g_cHand;
        XrResult rr = n_xrCreateAction(g_cSet, &ai, &out);
        if (XR_FAILED(rr)) {
            logf_("контроллеры: xrCreateAction %s не удался (%d)", name, (int)rr);
            out = XR_NULL_HANDLE;
        }
    };
    mk(g_cAim, "ctl_aim", "Aim", XR_ACTION_TYPE_POSE_INPUT);
    mk(g_cTrig, "ctl_trigger", "Trigger", XR_ACTION_TYPE_FLOAT_INPUT);
    mk(g_cGrip, "ctl_grip", "Grip", XR_ACTION_TYPE_FLOAT_INPUT);
    mk(g_cPrim, "ctl_primary", "Primary", XR_ACTION_TYPE_BOOLEAN_INPUT);
    if (!g_cAim || !g_cTrig || !g_cGrip || !g_cPrim) g_cSet = XR_NULL_HANDLE;
}

XrResult XRAPI_CALL layer_xrSuggestInteractionProfileBindings(XrInstance inst, const XrInteractionProfileSuggestedBinding* sb) {
    if (!sb || g_cSet == XR_NULL_HANDLE || !n_xrStringToPath) return n_xrSuggestBindings(inst, sb);
    std::string prof = pathStr(sb->interactionProfile);
    const CtlProfile* cp = nullptr;
    for (const auto& c : kCtlProfiles)
        if (prof == c.name) cp = &c;
    if (!cp) {
        logf_("привязки игры: профиль %s (свои привязки слоя не добавляются)", prof.c_str());
        return n_xrSuggestBindings(inst, sb);
    }
    std::vector<XrActionSuggestedBinding> b(sb->suggestedBindings, sb->suggestedBindings + sb->countSuggestedBindings);
    int added = 0;
    auto add = [&](XrAction a, const std::string& path) {
        XrPath xp = XR_NULL_PATH;
        if (a != XR_NULL_HANDLE && XR_SUCCEEDED(n_xrStringToPath(g_inst, path.c_str(), &xp))) {
            b.push_back({a, xp});
            ++added;
        }
    };
    for (int h = 0; h < 2; ++h) {
        std::string hp = h ? "/user/hand/right/input/" : "/user/hand/left/input/";
        add(g_cAim, hp + "aim/pose");
        add(g_cTrig, hp + cp->trig);
        if (cp->grip) add(g_cGrip, hp + cp->grip);
        add(g_cPrim, hp + (h ? cp->primR : cp->primL));
    }
    XrInteractionProfileSuggestedBinding m = *sb;
    m.countSuggestedBindings = (uint32_t)b.size();
    m.suggestedBindings = b.data();
    XrResult r = n_xrSuggestBindings(inst, &m);
    if (XR_SUCCEEDED(r)) {
        logf_("привязки игры: профиль %s, добавлено привязок слоя: %d", prof.c_str(), added);
        return r;
    }
    logf_("привязки игры: профиль %s, с привязками слоя отказ (%d), передаю как есть", prof.c_str(), (int)r);
    return n_xrSuggestBindings(inst, sb);
}

XrResult XRAPI_CALL layer_xrAttachSessionActionSets(XrSession session, const XrSessionActionSetsAttachInfo* ai) {
    if (!ai || g_cSet == XR_NULL_HANDLE) return n_xrAttachActionSets(session, ai);
    std::vector<XrActionSet> sets(ai->actionSets, ai->actionSets + ai->countActionSets);
    sets.push_back(g_cSet);
    XrSessionActionSetsAttachInfo m = *ai;
    m.countActionSets = (uint32_t)sets.size();
    m.actionSets = sets.data();
    XrResult r = n_xrAttachActionSets(session, &m);
    if (XR_FAILED(r)) {
        logf_("контроллеры: attach с набором слоя не удался (%d), передаю как есть", (int)r);
        return n_xrAttachActionSets(session, ai);
    }
    ctlTeardown();
    bool ok = true;
    for (int h = 0; h < 2; ++h) {
        XrActionSpaceCreateInfo sp{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        sp.action = g_cAim;
        sp.subactionPath = g_cHand[h];
        sp.poseInActionSpace.orientation.w = 1.0f;
        if (XR_FAILED(n_xrCreateActionSpace(session, &sp, &g_cSpace[h]))) {
            g_cSpace[h] = XR_NULL_HANDLE;
            ok = false;
        }
    }
    g_cAttached = ok;
    logf_("контроллеры: набор действий слоя подключён (%s)", ok ? "OK" : "пространства не созданы");
    return r;
}

void ctlReadStates(XrSession session) {
        for (int h = 0; h < 2; ++h) {
            XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
            gi.subactionPath = g_cHand[h];
            XrActionStateFloat sf{XR_TYPE_ACTION_STATE_FLOAT};
            gi.action = g_cTrig;
            g_ctlIn[h].trig = (XR_SUCCEEDED(n_xrGetActionStateFloat(session, &gi, &sf)) && sf.isActive) ? sf.currentState : 0.f;
            sf = XrActionStateFloat{XR_TYPE_ACTION_STATE_FLOAT};
            gi.action = g_cGrip;
            g_ctlIn[h].grip = (XR_SUCCEEDED(n_xrGetActionStateFloat(session, &gi, &sf)) && sf.isActive) ? sf.currentState : 0.f;
            XrActionStateBoolean sbn{XR_TYPE_ACTION_STATE_BOOLEAN};
            gi.action = g_cPrim;
            XrResult rb = n_xrGetActionStateBoolean(session, &gi, &sbn);
            g_ctlIn[h].prim = XR_SUCCEEDED(rb) && sbn.isActive && sbn.currentState;
        }
        // диагностика ввода: какие действия активны у рантайма и когда нажимаются (в журнал только изменения)
        for (int h = 0; h < 2; ++h) {
            XrActionStateGetInfo di{XR_TYPE_ACTION_STATE_GET_INFO};
            di.subactionPath = g_cHand[h];
            XrActionStateFloat f1{XR_TYPE_ACTION_STATE_FLOAT};
            XrActionStateFloat f2{XR_TYPE_ACTION_STATE_FLOAT};
            XrActionStateBoolean b1{XR_TYPE_ACTION_STATE_BOOLEAN};
            di.action = g_cTrig;
            XrResult r1 = n_xrGetActionStateFloat(session, &di, &f1);
            di.action = g_cGrip;
            XrResult r2 = n_xrGetActionStateFloat(session, &di, &f2);
            di.action = g_cPrim;
            XrResult r3 = n_xrGetActionStateBoolean(session, &di, &b1);
            int act[3] = {XR_SUCCEEDED(r1) ? (int)f1.isActive : -(int)r1, XR_SUCCEEDED(r2) ? (int)f2.isActive : -(int)r2,
                          XR_SUCCEEDED(r3) ? (int)b1.isActive : -(int)r3};
            for (int k = 0; k < 3; ++k)
                if (act[k] != g_ctlAct[h][k]) {
                    g_ctlAct[h][k] = act[k];
                    logf_("контроллер %s: действие «%s» %s (код %d)", h ? "правый" : "левый", k == 0 ? "курок" : (k == 1 ? "грип" : "A/X"),
                          act[k] == 1 ? "активно" : "НЕ активно (нет привязки у рантайма?)", act[k]);
                }
            {
                float vals[3] = {f1.currentState, f2.currentState, b1.currentState ? 1.f : 0.f};
                for (int k = 0; k < 3; ++k)
                    if (std::fabs(vals[k] - g_ctlLogVal[h][k]) >= 0.15f) {
                        g_ctlLogVal[h][k] = vals[k];
                        logf_("контроллер %s: значение «%s» = %.2f (активно %d)", h ? "правый" : "левый",
                              k == 0 ? "курок" : (k == 1 ? "грип" : "A/X"), vals[k], act[k]);
                    }
            }
            int dn[3] = {f1.currentState > 0.1f, f2.currentState > 0.1f, (int)b1.currentState};
            for (int k = 0; k < 3; ++k)
                if (dn[k] != g_ctlBtn[h][k]) {
                    g_ctlBtn[h][k] = dn[k];
                    logf_("контроллер %s: %s %s", h ? "правый" : "левый", k == 0 ? "курок" : (k == 1 ? "грип" : "A/X"), dn[k] ? "нажат" : "отпущен");
                }
        }
        if (n_xrEnumBound && (g_ctlSyncN % 300) == 0)
            for (int h = 0; h < 2; ++h) {
                std::string sig;
                XrAction acts[3] = {g_cTrig, g_cGrip, g_cPrim};
                const char* an[3] = {"курок", "грип", "A/X"};
                for (int k = 0; k < 3; ++k) {
                    XrBoundSourcesForActionEnumerateInfo bi{XR_TYPE_BOUND_SOURCES_FOR_ACTION_ENUMERATE_INFO};
                    bi.action = acts[k];
                    uint32_t cnt = 0;
                    XrPath src[16];
                    XrResult rr = n_xrEnumBound(session, &bi, 16, &cnt, src);
                    sig += std::string(an[k]) + ": ";
                    if (XR_FAILED(rr)) sig += "ошибка " + std::to_string((int)rr);
                    else {
                        sig += std::to_string(cnt) + " ист.";
                        for (uint32_t i = 0; i < cnt && i < 16; ++i) sig += " " + pathStr(src[i]);
                    }
                    sig += "; ";
                }
                if (sig != g_ctlBound[h]) {
                    g_ctlBound[h] = sig;
                    logf_("контроллер %s: источники привязок: %s", h ? "правый" : "левый", sig.c_str());
                }
            }
        if (n_xrGetCurProfile && (g_ctlSyncN++ % 300) == 0)
            for (int h = 0; h < 2; ++h) {
                XrInteractionProfileState ps{XR_TYPE_INTERACTION_PROFILE_STATE};
                if (XR_SUCCEEDED(n_xrGetCurProfile(session, g_cHand[h], &ps))) {
                    std::string nm = ps.interactionProfile ? pathStr(ps.interactionProfile) : "(нет)";
                    if (nm != g_ctlLogProf[h]) {
                        g_ctlLogProf[h] = nm;
                        logf_("контроллер %s: профиль рантайма %s", h ? "правый" : "левый", nm.c_str());
                    }
                }
            }
}

XrResult XRAPI_CALL layer_xrSyncActions(XrSession session, const XrActionsSyncInfo* si) {
    if (!g_cAttached || !si) return n_xrSyncActions(session, si);
    std::vector<XrActiveActionSet> as(si->activeActionSets, si->activeActionSets + si->countActiveActionSets);
    bool has = false;
    for (const auto& a : as)
        if (a.actionSet == g_cSet) has = true;
    XrResult r;
    if (has) {
        r = n_xrSyncActions(session, si);
    } else {
        as.push_back({g_cSet, XR_NULL_PATH});
        XrActionsSyncInfo m = *si;
        m.countActiveActionSets = (uint32_t)as.size();
        m.activeActionSets = as.data();
        r = n_xrSyncActions(session, &m);
        if (XR_FAILED(r)) return n_xrSyncActions(session, si);  // набор слоя мешает: игра важнее
    }
    if (XR_SUCCEEDED(r)) {
        g_ctlGameSyncs++;
        g_ctlSyncFrame = g_frame;
        ctlReadStates(session);
    }
    return r;
}

XrResult XRAPI_CALL layer_xrDestroyInstance(XrInstance inst) {
    logf_("xrDestroyInstance");
    teardownSession();
    XrResult r = n_xrDestroyInstance(inst);
    netClose();
    return r;
}

XrResult XRAPI_CALL layer_xrGetInstanceProcAddr(XrInstance inst, const char* name,
                                                PFN_xrVoidFunction* fn) {
    if (!g_next) return XR_ERROR_HANDLE_INVALID;
    XrResult r = g_next(inst, name, fn);
    if (XR_FAILED(r) || !name || !fn) return r;
    if (!strcmp(name, "xrCreateSession"))
        *fn = reinterpret_cast<PFN_xrVoidFunction>(layer_xrCreateSession);
    else if (!strcmp(name, "xrDestroySession"))
        *fn = reinterpret_cast<PFN_xrVoidFunction>(layer_xrDestroySession);
    else if (!strcmp(name, "xrEndFrame"))
        *fn = reinterpret_cast<PFN_xrVoidFunction>(layer_xrEndFrame);
    else if (!strcmp(name, "xrCreateReferenceSpace"))
        *fn = reinterpret_cast<PFN_xrVoidFunction>(layer_xrCreateReferenceSpace);
    else if (!strcmp(name, "xrLocateViews"))
        *fn = reinterpret_cast<PFN_xrVoidFunction>(layer_xrLocateViews);
    else if (!strcmp(name, "xrDestroyInstance"))
        *fn = reinterpret_cast<PFN_xrVoidFunction>(layer_xrDestroyInstance);
    else if (!strcmp(name, "xrSuggestInteractionProfileBindings") && g_cSet != XR_NULL_HANDLE && n_xrSuggestBindings)
        *fn = reinterpret_cast<PFN_xrVoidFunction>(layer_xrSuggestInteractionProfileBindings);
    else if (!strcmp(name, "xrAttachSessionActionSets") && g_cSet != XR_NULL_HANDLE && n_xrAttachActionSets)
        *fn = reinterpret_cast<PFN_xrVoidFunction>(layer_xrAttachSessionActionSets);
    else if (!strcmp(name, "xrSyncActions") && g_cSet != XR_NULL_HANDLE && n_xrSyncActions)
        *fn = reinterpret_cast<PFN_xrVoidFunction>(layer_xrSyncActions);
    return r;
}

#define LOAD(fnName) \
    g_next(*inst, #fnName, reinterpret_cast<PFN_xrVoidFunction*>(&n_##fnName))

XrResult XRAPI_CALL layer_xrCreateApiLayerInstance(const XrInstanceCreateInfo* ci,
                                                   const XrApiLayerCreateInfo* li,
                                                   XrInstance* inst) {
    openLog();
    logf_("xrCreateApiLayerInstance, приложение: %s", ci ? ci->applicationInfo.applicationName : "?");
    if (!ci || !li || !li->nextInfo) return XR_ERROR_INITIALIZATION_FAILED;

    XrApiLayerCreateInfo next = *li;
    next.nextInfo = li->nextInfo->next;
    PFN_xrGetInstanceProcAddr gipa = li->nextInfo->nextGetInstanceProcAddr;
    PFN_xrCreateApiLayerInstance create = li->nextInfo->nextCreateApiLayerInstance;

    // Добавляем XR_EXT_hand_tracking, если приложение (IL-2 через OpenComposite) его не просило.
    std::vector<const char*> exts(ci->enabledExtensionNames,
                                  ci->enabledExtensionNames + ci->enabledExtensionCount);
    bool has = false;
    for (const char* e : exts)
        if (!strcmp(e, XR_EXT_HAND_TRACKING_EXTENSION_NAME)) has = true;

    XrResult r;
    if (has) {
        r = create(ci, &next, inst);
        g_handExt = XR_SUCCEEDED(r);
    } else {
        exts.push_back(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
        XrInstanceCreateInfo mod = *ci;
        mod.enabledExtensionCount = (uint32_t)exts.size();
        mod.enabledExtensionNames = exts.data();
        r = create(&mod, &next, inst);
        if (XR_SUCCEEDED(r)) {
            g_handExt = true;
        } else {
            logf_("инстанс с XR_EXT_hand_tracking не создан (%d), пробую без него", (int)r);
            r = create(ci, &next, inst);
            g_handExt = false;
        }
    }
    if (XR_FAILED(r)) return r;

    g_next = gipa;
    g_inst = *inst;
    LOAD(xrStringToPath);
    LOAD(xrPathToString);
    LOAD(xrCreateActionSet);
    LOAD(xrDestroyActionSet);
    LOAD(xrCreateAction);
    g_next(*inst, "xrSuggestInteractionProfileBindings", reinterpret_cast<PFN_xrVoidFunction*>(&n_xrSuggestBindings));
    g_next(*inst, "xrAttachSessionActionSets", reinterpret_cast<PFN_xrVoidFunction*>(&n_xrAttachActionSets));
    LOAD(xrSyncActions);
    g_next(*inst, "xrGetCurrentInteractionProfile", reinterpret_cast<PFN_xrVoidFunction*>(&n_xrGetCurProfile));
    LOAD(xrCreateActionSpace);
    LOAD(xrGetActionStateFloat);
    LOAD(xrGetActionStateBoolean);
    g_next(*inst, "xrEnumerateBoundSourcesForAction", reinterpret_cast<PFN_xrVoidFunction*>(&n_xrEnumBound));
    ctlCreateActions();
    LOAD(xrCreateSession);
    LOAD(xrDestroySession);
    LOAD(xrDestroyInstance);
    LOAD(xrEndFrame);
    LOAD(xrCreateReferenceSpace);
    LOAD(xrDestroySpace);
    LOAD(xrLocateSpace);
    LOAD(xrLocateViews);
    LOAD(xrGetInstanceProperties);
    LOAD(xrGetSystem);
    LOAD(xrGetSystemProperties);
    LOAD(xrCreateSwapchain);
    LOAD(xrDestroySwapchain);
    LOAD(xrEnumerateSwapchainFormats);
    LOAD(xrEnumerateSwapchainImages);
    LOAD(xrAcquireSwapchainImage);
    LOAD(xrWaitSwapchainImage);
    LOAD(xrReleaseSwapchainImage);
    g_next(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties",
           reinterpret_cast<PFN_xrVoidFunction*>(&n_xrEnumExt));
    if (g_handExt) {
        LOAD(xrCreateHandTrackerEXT);
        LOAD(xrDestroyHandTrackerEXT);
        LOAD(xrLocateHandJointsEXT);
        if (!n_xrCreateHandTrackerEXT || !n_xrLocateHandJointsEXT || !n_xrDestroyHandTrackerEXT) {
            logf_("функции hand tracking не найдены, трекинг рук отключён");
            g_handExt = false;
        }
    }
    logf_("hand tracking расширение: %s", g_handExt ? "ВКЛЮЧЕНО" : "НЕДОСТУПНО в этом рантайме");
    netInit();
    return r;
}

}  // namespace

extern "C" __declspec(dllexport) XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(
    const XrNegotiateLoaderInfo* loaderInfo, const char* /*layerName*/,
    XrNegotiateApiLayerRequest* req) {
    openLog();
    {
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        logf_("DLL загружена лоадером (версия слоя %s, %s, pid %lu, %s)", LAYER_VERSION_STR, exe, GetCurrentProcessId(),
              sizeof(void*) == 8 ? "64-бит" : "32-бит");
    }
    if (!loaderInfo || !req || loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        req->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST)
        return XR_ERROR_INITIALIZATION_FAILED;
    req->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    req->layerApiVersion = XR_CURRENT_API_VERSION;
    req->getInstanceProcAddr = layer_xrGetInstanceProcAddr;
    req->createApiLayerInstance = layer_xrCreateApiLayerInstance;
    return XR_SUCCESS;
}

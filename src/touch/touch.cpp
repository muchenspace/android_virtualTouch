#include "touch/touch.h"

#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {
constexpr int kAbsTrackingIdMax = 0xffff;
constexpr int kVendorId = 0x6c90;
constexpr int kProductId = 0x8fb0;

bool writeUinput(int fd, const void *data, size_t bytes)
{
    ssize_t size;
    do
    {
        size = write(fd, data, bytes);
    } while (size < 0 && errno == EINTR);
    if (size == static_cast<ssize_t>(bytes)) return true;
    printf("[ERROR] 写入 uinput 失败: %s\n", size < 0 ? strerror(errno) : "写入不完整");
    return false;
}
} // namespace

touch::touch()
{
    try
    {
        if (init()) return;
    }
    catch (const std::exception &e)
    {
        printf("[ERROR] 初始化触摸设备失败: %s\n", e.what());
    }
    closeTouch();
}

touch::~touch()
{
    closeTouch();
}

bool touch::isReady() const
{
    return deviceCreated && !quitFlag.load();
}

bool touch::init()
{
    // 抽象 Unix 域地址随进程退出释放，无需锁文件
    sockaddr_un addr{AF_UNIX, "\0android_virtualTouch.muchen"};
    instanceFd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (instanceFd < 0 || bind(instanceFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
    {
        printf("[ERROR] 单实例检查失败: %s\n", errno == EADDRINUSE ? "已有实例运行" : strerror(errno));
        return false;
    }
    quitFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (quitFd < 0)
    {
        printf("[ERROR] 创建退出通知失败: %s\n", strerror(errno));
        return false;
    }
    if (!InitScreenInfo() || !InitTouchScreenInfo() || !createUinputDevice()) return false;
    updateScreenInfo();//首帧前获取方向，完成后再独占物理屏
    if (!startPassthrough()) return false;
    getScreenOrientationThread = std::thread(&touch::GetScreenOrientation, this);
    return true;
}

void touch::requestStop()
{
    if (quitFlag.exchange(true) || quitFd < 0) return;
    // 不读走退出通知，让所有等待 quitFd 的线程都能被唤醒
    while (eventfd_write(quitFd, 1) < 0 && errno == EINTR) {}
}

void touch::closeTouch()
{
    requestStop();
    if (passthroughThread.joinable()) passthroughThread.join();
    else releaseDevices();//初始化失败，透传线程还没启动
    if (getScreenOrientationThread.joinable()) getScreenOrientationThread.join();
    if (deviceCreated)
    {
        ioctl(uinputFd, UI_DEV_DESTROY);
        deviceCreated = false;
    }
    if (uinputFd >= 0) close(uinputFd);
    if (quitFd >= 0) close(quitFd);
    if (instanceFd >= 0) close(instanceFd);
    uinputFd = quitFd = instanceFd = -1;
}

// ---------------- uinput 设备 ----------------

bool touch::configureUinputCapabilities()
{
    return ioctl(uinputFd, UI_SET_PROPBIT, INPUT_PROP_DIRECT) == 0 &&
           ioctl(uinputFd, UI_SET_EVBIT, EV_ABS) == 0 &&
           ioctl(uinputFd, UI_SET_EVBIT, EV_SYN) == 0 &&
           ioctl(uinputFd, UI_SET_ABSBIT, ABS_MT_SLOT) == 0 &&
           ioctl(uinputFd, UI_SET_ABSBIT, ABS_MT_POSITION_X) == 0 &&
           ioctl(uinputFd, UI_SET_ABSBIT, ABS_MT_POSITION_Y) == 0 &&
           ioctl(uinputFd, UI_SET_ABSBIT, ABS_MT_TRACKING_ID) == 0;
}

bool touch::createUinputDevice()
{
    uinputFd = open("/dev/uinput", O_RDWR | O_CLOEXEC);
    if (uinputFd < 0)
    {
        printf("[ERROR] 打开 /dev/uinput 失败: %s\n", strerror(errno));
        return false;
    }
    if (!configureUinputCapabilities())
    {
        printf("[ERROR] 设置虚拟触摸屏能力失败: %s\n", strerror(errno));
        return false;
    }

    uinput_user_dev usetup{};
    usetup.id.bustype = BUS_SPI;
    usetup.id.vendor = kVendorId;
    usetup.id.product = kProductId;
    strcpy(usetup.name, kDeviceName);
    usetup.absmax[ABS_MT_SLOT] = kTotalSlotCount - 1;
    usetup.absmax[ABS_MT_POSITION_X] = screenInfo.width - 1;
    usetup.absmax[ABS_MT_POSITION_Y] = screenInfo.height - 1;
    usetup.absmax[ABS_MT_TRACKING_ID] = kAbsTrackingIdMax;

    if (!writeUinput(uinputFd, &usetup, sizeof(usetup))) return false;
    if (ioctl(uinputFd, UI_DEV_CREATE) < 0)
    {
        printf("[ERROR] 创建虚拟触摸屏失败: %s\n", strerror(errno));
        return false;
    }
    deviceCreated = true;
    printf("[INFO] 虚拟触摸屏创建成功 (\"%s\")\n", usetup.name);
    return true;
}

// ---------------- 触摸帧上报 ----------------

int touch::nextTrackingId(int index)
{
    // 低 4 位为槽号，高 12 位为该槽的按下次数
    return (trackingIds[index]++ * kTotalSlotCount + index) & kAbsTrackingIdMax;
}

void touch::addUp(int slot)
{
    frame[count++] = {{}, EV_ABS, ABS_MT_SLOT, slot};
    frame[count++] = {{}, EV_ABS, ABS_MT_TRACKING_ID, -1};
}

void touch::addPoint(int slot, int x, int y, bool down)
{
    // 移动时用 -1 省略没有变化的轴
    if (x < 0 && y < 0) return;
    frame[count++] = {{}, EV_ABS, ABS_MT_SLOT, slot};
    if (down) frame[count++] = {{}, EV_ABS, ABS_MT_TRACKING_ID, nextTrackingId(slot)};
    if (x >= 0) frame[count++] = {{}, EV_ABS, ABS_MT_POSITION_X, x};
    if (y >= 0) frame[count++] = {{}, EV_ABS, ABS_MT_POSITION_Y, y};
}

bool touch::writeFrame()
{
    if (!count) return true;
    frame[count++] = {{}, EV_SYN, SYN_REPORT, 0};
    size_t bytes = count * sizeof(input_event);
    count = 0;
    if (writeUinput(uinputFd, frame, bytes)) return true;
    requestStop();
    return false;
}

void touch::releaseFingers(bool all)
{
    std::lock_guard<std::mutex> lock(touchMutex);
    for (int i = 0; i < kPhysicalSlotCount; ++i)
    {
        if (physicalMask & (1U << i)) addUp(i);
    }
    if (all)
    {
        for (int i = 0; i < kSimulatedSlotCount; ++i)
        {
            if (fingers[i].isDown) addUp(kSimulatedSlotBase + i);
            fingers[i] = {};
        }
    }
    writeFrame();
    physicalFd = -1;
    physicalMask = 0;
}

// ---------------- 模拟触摸 ----------------

int touch::GetIndexById(int id, bool allocate) const
{
    int freeIndex = -1;
    for (int i = 0; i < kSimulatedSlotCount; ++i)
    {
        if (fingers[i].isDown && fingers[i].id == id) return i;
        if (!fingers[i].isDown && freeIndex < 0) freeIndex = i;
    }
    return allocate ? freeIndex : -1;
}

void touch::updateFinger(const int &id, const Vector2 &pos, bool down)
{
    if (!std::isfinite(pos.x) || !std::isfinite(pos.y)) return;
    std::lock_guard<std::mutex> lock(touchMutex);
    if (!isReady()) return;
    int index = GetIndexById(id, down);
    if (index < 0)
    {
        if (down) printf("[WARN] 模拟触摸槽位已满，忽略按下请求 (id: %d)\n", id);
        return;
    }

    auto &finger = fingers[index];
    Vector2 newPos = screenToTouchCoords(pos);
    int x = static_cast<int>(newPos.x), y = static_cast<int>(newPos.y);
    int slot = kSimulatedSlotBase + index;
    if (!finger.isDown) addPoint(slot, x, y, true);
    else addPoint(slot, x != finger.x ? x : -1, y != finger.y ? y : -1, false);
    if (writeFrame()) finger = {x, y, id, true};
}

void touch::touchDown(const int &id, const Vector2 &pos)
{
    updateFinger(id, pos, true);
}

void touch::touchMove(const int &id, const Vector2 &pos)
{
    updateFinger(id, pos, false);
}

void touch::touchUp(const int &id)
{
    std::lock_guard<std::mutex> lock(touchMutex);
    if (!isReady()) return;
    int index = GetIndexById(id);
    if (index < 0) return;
    addUp(kSimulatedSlotBase + index);
    if (writeFrame()) fingers[index] = {};
}

// ---------------- 屏幕方向与坐标换算 ----------------

bool touch::InitScreenInfo()
{
    FILE *pipe = popen("exec /system/bin/wm size", "r");
    if (!pipe) return false;
    char line[128];
    while (fgets(line, sizeof(line), pipe))
    {
        int w, h;
        if (sscanf(line, "Override size: %dx%d", &w, &h) == 2)
        {
            screenInfo = {w, h};
            break;
        }
        if (sscanf(line, "Physical size: %dx%d", &w, &h) == 2) screenInfo = {w, h};
    }
    pclose(pipe);
    if (screenInfo.width <= 1 || screenInfo.height <= 1)
    {
        printf("[ERROR] 获取屏幕分辨率失败\n");
        return false;
    }
    displayInfo = screenInfo;
    printf("[INFO] 屏幕分辨率: %dx%d\n", screenInfo.width, screenInfo.height);
    return true;
}

void touch::updateScreenInfo()
{
    FILE *pipe = popen("exec /system/bin/dumpsys -t 1 display", "r");
    if (!pipe) return;
    char line[1024];
    int rotation = -1, w = 0, h = 0;
    while (fgets(line, sizeof(line), pipe))
    {
        if (rotation >= 0 && w > 1 && h > 1) continue;
        char *viewport = strstr(line, "displayId=0,");
        if (!viewport)
        {
            if (rotation < 0) sscanf(line, " mCurrentOrientation=%d", &rotation);
            continue;
        }

        // Android 17 在方向和逻辑尺寸之间增加了密度字段，分别查找
        if (char *end = strchr(viewport, '}')) *end = '\0';
        if (const char *orientation = strstr(viewport, "orientation="))
            sscanf(orientation, "orientation=%d", &rotation);
        if (const char *bounds = strstr(viewport, "logicalFrame="))
            sscanf(bounds, "logicalFrame=Rect(0, 0 - %d, %d)", &w, &h);
    }
    pclose(pipe);
    if (rotation < 0 || rotation > 3) return;
    std::lock_guard<std::mutex> lock(touchMutex);
    displayInfo.orientation = rotation;
    if (w > 1 && h > 1)
    {
        if (rotation % 2) std::swap(w, h);
        displayInfo.width = w;
        displayInfo.height = h;
    }
}

void touch::GetScreenOrientation()
{
    pollfd pfd{quitFd, POLLIN, 0};
    while (!quitFlag.load())
    {
        int ret = poll(&pfd, 1, 1000);
        if (ret < 0 && errno == EINTR) continue;
        if (ret != 0) break;
        updateScreenInfo();
    }
}

Vector2 touch::screenToTouchCoords(const Vector2 &pos) const
{
    float w = static_cast<float>(displayInfo.width - 1);
    float h = static_cast<float>(displayInfo.height - 1);
    Vector2 point = pos;
    switch (displayInfo.orientation)
    {
        case 1: point = {w - pos.y, pos.x}; break;
        case 2: point = {w - pos.x, h - pos.y}; break;
        case 3: point = {pos.y, h - pos.x}; break;
    }
    point.x = std::clamp(point.x, 0.0f, w) * static_cast<float>(screenInfo.width - 1) / w;
    point.y = std::clamp(point.y, 0.0f, h) * static_cast<float>(screenInfo.height - 1) / h;
    return point;
}

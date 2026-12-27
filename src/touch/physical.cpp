#include "touch/touch.h"

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>

namespace {
constexpr int kReadBatchSize = 64;
constexpr int kMaxDeviceSlots = 1024;
constexpr unsigned kPhysicalSlots = (1U << kPhysicalSlotCount) - 1;

bool isTouchScreen(int fd, input_absinfo &slot, input_absinfo &x, input_absinfo &y)
{
    unsigned long props{};
    ioctl(fd, EVIOCGPROP(sizeof(props)), &props);
    if ((props & (1UL << INPUT_PROP_POINTER)) && !(props & (1UL << INPUT_PROP_DIRECT))) return false;

    unsigned long long axes{};
    constexpr auto required = (1ULL << ABS_MT_SLOT) | (1ULL << ABS_MT_TRACKING_ID) |
                              (1ULL << ABS_MT_POSITION_X) | (1ULL << ABS_MT_POSITION_Y);
    // 部分真机未声明 INPUT_PROP_DIRECT，按 Type B 需要的轴识别
    return ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(axes)), &axes) >= 0 && (axes & required) == required &&
           ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &slot) >= 0 && slot.minimum == 0 &&
           slot.maximum >= 0 && slot.maximum < kMaxDeviceSlots &&
           ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &x) >= 0 && x.minimum < x.maximum &&
           ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &y) >= 0 && y.minimum < y.maximum;
}

int scaleAxis(int value, int minimum, double ratio, int length)
{
    double pos = (static_cast<double>(value) - minimum) * ratio;
    return static_cast<int>(std::round(std::clamp(pos, 0.0, static_cast<double>(length - 1))));
}
} // namespace

// ---------------- 物理触摸屏初始化 ----------------

bool touch::InitTouchScreenInfo()
{
    std::unique_ptr<DIR, decltype(&closedir)> dir(opendir("/dev/input"), closedir);
    if (!dir)
    {
        printf("[ERROR] 打开 /dev/input 失败: %s\n", strerror(errno));
        return false;
    }
    while (dirent *entry = readdir(dir.get()))
    {
        if (strncmp(entry->d_name, "event", 5) != 0) continue;
        int fd = openat(dirfd(dir.get()), entry->d_name, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        char name[UINPUT_MAX_NAME_SIZE]{};
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 && strcmp(name, kDeviceName) == 0)
        {
            close(fd);
            printf("[ERROR] 已存在同名虚拟触摸屏，请检查旧进程是否仍在运行\n");
            return false;
        }
        input_absinfo slot{}, absX{}, absY{};
        if (!isTouchScreen(fd, slot, absX, absY))
        {
            close(fd);
            continue;
        }
        touchDevice &dev = touchScreen.emplace_back();
        dev.fd = fd;
        dev.slots.resize(static_cast<size_t>(slot.maximum) + 1);
        dev.minX = absX.minimum;
        dev.minY = absY.minimum;
        dev.ratioX = (screenInfo.width - 1) / (static_cast<double>(absX.maximum) - dev.minX);
        dev.ratioY = (screenInfo.height - 1) / (static_cast<double>(absY.maximum) - dev.minY);
        printf("[INFO] 候选触摸节点 /dev/input/%s (%s)，槽数: %zu\n", entry->d_name, name, dev.slots.size());
    }
    if (touchScreen.empty()) printf("[ERROR] 未找到可用的 Type B 物理触摸屏\n");
    return !touchScreen.empty();
}

bool touch::startPassthrough()
{
    std::vector<pollfd> fds;
    fds.reserve(touchScreen.size() + 1);
    fds.push_back({quitFd, POLLIN, 0});
    for (auto &dev: touchScreen)
    {
        if (ioctl(dev.fd, EVIOCGRAB, 1) == 0 && syncPhysicalState(dev))
        {
            fds.push_back({dev.fd, POLLIN, 0});
            continue;
        }
        if (quitFlag.load()) return false;
        printf("[WARN] 跳过不可用的触摸节点 (fd: %d): %s\n", dev.fd, strerror(errno));
        close(dev.fd);
        dev.fd = -1;
    }
    std::erase_if(touchScreen, [](const touchDevice &dev) { return dev.fd < 0; });
    if (touchScreen.empty()) return false;
    passthroughThread = std::thread(&touch::PTScreenEventPassthrough, this, std::move(fds));
    return true;
}

void touch::releaseDevices()
{
    for (auto &dev: touchScreen)
    {
        if (dev.fd >= 0) close(dev.fd);//关闭最后一个描述符自动解除 EVIOCGRAB
    }
    touchScreen.clear();
}

// ---------------- 物理触摸透传 ----------------

void touch::PTScreenEventPassthrough(std::vector<pollfd> fds)
{
    size_t remaining = touchScreen.size();
    while (remaining && !quitFlag.load())
    {
        int ret = poll(fds.data(), static_cast<nfds_t>(fds.size()), -1);
        if (ret < 0 && errno == EINTR) continue;
        if (ret < 0 || fds[0].revents) break;
        for (size_t i = 0; i < touchScreen.size(); ++i)
        {
            auto &pfd = fds[i + 1];
            if (!pfd.revents) continue;
            auto &dev = touchScreen[i];
            if (pfd.revents == POLLIN && readPhysicalEvents(dev)) continue;
            if (quitFlag.load()) break;
            printf("[WARN] 触摸节点异常，停止监听 (fd: %d)\n", dev.fd);
            if (physicalFd == dev.fd) releaseFingers(false);
            close(dev.fd);
            pfd.fd = dev.fd = -1;//poll 忽略负数 fd，不影响其他候选节点
            --remaining;
        }
    }
    requestStop();
    releaseDevices();//异常退出时立即交还物理触摸，不依赖调用方析构
    releaseFingers(true);
}

bool touch::readPhysicalEvents(touchDevice &dev)
{
    input_event events[kReadBatchSize];
    ssize_t size = read(dev.fd, events, sizeof(events));
    if (size < 0 && (errno == EAGAIN || errno == EINTR)) return true;
    if (size <= 0) return false;

    size_t eventCount = static_cast<size_t>(size) / sizeof(input_event);
    for (size_t i = 0; i < eventCount; ++i)
    {
        const input_event &ie = events[i];
        if (ie.type == EV_SYN && ie.code == SYN_DROPPED)
        {
            dev.dropped = true;
        }
        else if (ie.type == EV_SYN && ie.code == SYN_REPORT)
        {
            // 快照包含本批余下事件的最新状态，不再重放旧帧
            if (dev.dropped) return syncPhysicalState(dev);
            if (!reportPhysicalFrame(dev)) return false;
        }
        else if (ie.type == EV_ABS && !dev.dropped)
        {
            updatePhysicalSlot(dev, ie.code, ie.value);
        }
    }
    return true;
}

void touch::updatePhysicalSlot(touchDevice &dev, int axis, int value)
{
    if (axis == ABS_MT_SLOT)
    {
        dev.currentSlot = value;
        return;
    }
    auto index = static_cast<size_t>(dev.currentSlot);
    if (index >= dev.slots.size()) return;
    auto &point = dev.slots[index];
    switch (axis)
    {
        case ABS_MT_TRACKING_ID:
            if (physicalFd >= 0 && physicalFd != dev.fd) return;
            if (point.trackingId == value) return;
            dev.contactsChanged = true;
            point.trackingId = value;
            break;
        case ABS_MT_POSITION_X:
            value = scaleAxis(value, dev.minX, dev.ratioX, screenInfo.width);
            if (point.x == value) return;
            point.x = value;
            point.movedX = true;
            break;
        case ABS_MT_POSITION_Y:
            value = scaleAxis(value, dev.minY, dev.ratioY, screenInfo.height);
            if (point.y == value) return;
            point.y = value;
            point.movedY = true;
            break;
        default:
            return;
    }
    dev.first = dev.end ? std::min(dev.first, index) : index;
    dev.end = std::max(dev.end, index + 1);
}

bool touch::syncPhysicalState(touchDevice &dev)
{
    // 旧帧由主循环分批丢弃，避免单个节点一直有数据时阻塞其他候选节点
    pollfd pfd{dev.fd, POLLIN, 0};
    if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN))
    {
        dev.dropped = true;
        return true;
    }

    input_absinfo slot{};
    int values[kMaxDeviceSlots + 1]{};
    const auto bytes = static_cast<unsigned>((dev.slots.size() + 1) * sizeof(int));
    for (int axis: {ABS_MT_TRACKING_ID, ABS_MT_POSITION_X, ABS_MT_POSITION_Y})
    {
        values[0] = axis;
        if (ioctl(dev.fd, EVIOCGMTSLOTS(bytes), values) < 0) return false;
        for (size_t i = 0; i < dev.slots.size(); ++i)
        {
            dev.currentSlot = static_cast<int>(i);
            updatePhysicalSlot(dev, axis, values[i + 1]);
        }
    }
    if (ioctl(dev.fd, EVIOCGABS(ABS_MT_SLOT), &slot) < 0) return false;
    dev.currentSlot = slot.value;
    dev.dropped = false;
    return reportPhysicalFrame(dev);
}

bool touch::reportPhysicalFrame(touchDevice &dev)
{
    // 单屏的一次手势只来自一个节点，空闲节点不能抬起正在按住的手指
    if (!dev.end) return true;
    if (physicalFd >= 0 && physicalFd != dev.fd)
    {
        for (size_t i = dev.first; i < dev.end; ++i)
            dev.slots[i].trackingId = -1;//丢弃本次按下，不能在另一节点抬起后重放
        dev.end = 0;
        dev.contactsChanged = false;
        return true;
    }
    std::lock_guard<std::mutex> lock(touchMutex);
    if (quitFlag.load()) return false;
    unsigned mask = physicalMask;
    if (dev.contactsChanged)
    {
        // 先回收抬起的槽位，满 10 指时等待中的触点可在同一帧补入
        for (auto &slot: dev.slots)
        {
            if (slot.index < 0 || slot.trackingId >= 0) continue;
            addUp(slot.index);
            mask &= ~(1U << slot.index);
            slot.index = -1;
        }
        dev.first = 0;
        dev.end = dev.slots.size();
        dev.contactsChanged = false;
    }

    for (size_t i = dev.first; i < dev.end; ++i)
    {
        auto &slot = dev.slots[i];
        if (slot.trackingId < 0) continue;
        bool first = slot.index < 0 || slot.trackingId != slot.reportedId;
        if (slot.index < 0)
        {
            // 有的屏用 10 以上的硬件槽号，始终映射到物理区 0~9
            if (mask == kPhysicalSlots) continue;
            slot.index = std::countr_one(mask);
            mask |= 1U << slot.index;
        }
        if (first) addPoint(slot.index, slot.x, slot.y, true);
        else addPoint(slot.index, slot.movedX ? slot.x : -1, slot.movedY ? slot.y : -1, false);
        slot.reportedId = slot.trackingId;
        slot.movedX = slot.movedY = false;
    }
    dev.end = 0;
    if (!writeFrame()) return false;
    physicalMask = mask;
    physicalFd = mask ? dev.fd : -1;
    return true;
}

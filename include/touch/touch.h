#pragma once

#include <linux/uinput.h>
#include <poll.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include "vector2.h"

// 槽位分区（Type B 协议）：
//   slot 0-9   物理触摸屏透传
//   slot 10-15 模拟触摸
// 单屏手机可能有多个相同的候选节点，全部监听，按实际触摸上报
constexpr int kPhysicalSlotCount = 10;
constexpr int kSimulatedSlotCount = 6;
constexpr int kPhysicalSlotBase = 0;
constexpr int kSimulatedSlotBase = kPhysicalSlotCount;
constexpr int kTotalSlotCount = kPhysicalSlotCount + kSimulatedSlotCount; // 虚拟设备声明的 slot 总数

struct screen
{
    int width{};
    int height{};
    int orientation{};
};

struct touchOBJ
{
    int x{0};
    int y{0};
    int id{0};
    bool isDown{false};
};

class touch
{
public:
    touch();
    ~touch();
    bool isReady() const;//初始化成功且透传正常
    void touchDown(const int& id,const Vector2 &pos);//按下,id可以是任何数
    void touchUp(const int& id);//释放
    void touchMove(const int& id,const Vector2 &pos);//x轴移动到x，y轴移动到y
private:
    static constexpr char kDeviceName[] = "Virtual Touch Screen for muchen";
    struct physicalSlot
    {
        int x{}, y{};
        int trackingId{-1}, reportedId{-1};//丢帧恢复时用已上报的 ID 判断是否换指
        int index{-1};//对应的物理输出槽，-1 表示尚未上报
        bool movedX{}, movedY{};
    };

    struct touchDevice
    {
        int fd{-1};
        int currentSlot{-1};
        bool dropped{}, contactsChanged{};
        size_t first{}, end{};//本帧更新的硬件槽位范围
        int minX{}, minY{};
        double ratioX{}, ratioY{};
        std::vector<physicalSlot> slots{};
    };

    int uinputFd{-1};
    int quitFd{-1};//同时唤醒透传线程和方向线程
    int instanceFd{-1};//进程退出后自动释放单实例标记
    bool deviceCreated{false};
    std::thread passthroughThread{};//统一监听所有疑似触摸节点
    std::thread getScreenOrientationThread{};//循环获取屏幕方向的线程
    std::mutex touchMutex;//保护模拟触点和共用的事件帧
    input_event frame[kPhysicalSlotCount * 6 + 1];//最多 10 指同时抬起再按下，加一个 SYN
    size_t count{};
    touchOBJ fingers[kSimulatedSlotCount]{};
    int physicalFd{-1};//仅在有手指按住时记录来源，抬起后重新接受所有候选节点
    unsigned physicalMask{};//当前按下的物理槽位
    unsigned short trackingIds[kTotalSlotCount]{};
    screen screenInfo{};//虚拟设备坐标范围，创建后固定
    screen displayInfo{};//当前逻辑分辨率和方向
    std::vector<touchDevice> touchScreen{};
    std::atomic<bool> quitFlag{false};
private:
    bool init();
    void requestStop();
    void closeTouch();
    void releaseDevices();
    bool InitTouchScreenInfo();
    bool configureUinputCapabilities();
    bool createUinputDevice();
    bool startPassthrough();
    void PTScreenEventPassthrough(std::vector<pollfd> fds);
    bool readPhysicalEvents(touchDevice &dev);
    bool syncPhysicalState(touchDevice &dev);
    void updatePhysicalSlot(touchDevice &dev, int axis, int value);
    bool reportPhysicalFrame(touchDevice &dev);
    void addUp(int slot);
    void addPoint(int slot, int x, int y, bool down);
    bool writeFrame();
    void releaseFingers(bool all);
    int nextTrackingId(int index);
    int GetIndexById(int id, bool allocate = false) const;
    void updateFinger(const int &id, const Vector2 &pos, bool down);
    bool InitScreenInfo();
    void updateScreenInfo();
    void GetScreenOrientation();//循环获取屏幕方向
    Vector2 screenToTouchCoords(const Vector2& pos) const;
};

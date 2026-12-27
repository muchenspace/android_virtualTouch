/*
                          _ooOoo_
                         o8888888o
                         88" . "88
                         (| -_- |)
                         O\  =  /O
                      ____/`---'\____
                    .'  \\|     |//  `.
                   /  \\|||  :  |||//  \
                  /  _||||| -:- |||||-  \
                  |   | \\\  -  /// |   |
                  | \_|  ''\---/''  |   |
                  \  .-\__  `-`  ___/-. /
                ___`. .'  /--.--\  `. . __
             ."" '<  `.___\_<|>_/___.'  >'"".
            | | :  `- \`.;`\ _ /`;.`/ - ` : | |
            \  \ `-.   \_ __\ /__ _/   .-` /  /
       ======`-.____`-.___\_____/___.-`____.-'======
                          `=---='
       ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^
                佛祖保佑                  永无BUG
                佛祖镇楼                  BUG辟易
           佛曰:
                   写字楼里写字间，写字间里程序员；
                   程序人员写程序，又拿程序换酒钱。
                   酒醒只在网上坐，酒醉还来网下眠；
                   酒醉酒醒日复日，网上网下年复年。
                   但愿老死电脑间，不愿鞠躬老板前；
                   奔驰宝马贵者趣，公交自行程序员。
                   别人笑我忒疯癫，我笑自己命太贱；
                   不见满街漂亮妹，哪个归得程序员？
                         ！！BUG退散！！
 */
#include <poll.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <unistd.h>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include "touch/touch.h"

int main()
{
    // 在创建线程前统一接收退出信号，由主线程正常析构触摸设备
    sigset_t mask;
    sigemptyset(&mask);
    for (int sig: {SIGINT, SIGTERM, SIGHUP}) sigaddset(&mask, sig);
    if (sigprocmask(SIG_BLOCK, &mask, nullptr) < 0)
    {
        perror("sigprocmask");
        return 1;
    }
    int signalFd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (signalFd < 0)
    {
        perror("signalfd");
        return 1;
    }
    touch touchTest;
    pollfd pfd{signalFd, POLLIN, 0};
    auto waitFor = [&](int ms)
    {
        if (!touchTest.isReady()) return false;
        int ret;
        do ret = poll(&pfd, 1, ms); while (ret < 0 && errno == EINTR);
        return ret == 0 && touchTest.isReady();
    };

    const int swipeId = 1;
    const int tapId = 2;

    const Vector2 swipeStart{500.0f, 1200.0f};
    const Vector2 swipeEnd{500.0f, 1000.0f};
    const Vector2 tapPos{500.0f, 700.0f};

    while (waitFor(0))
    {
        auto periodStart = std::chrono::steady_clock::now();

        while (std::chrono::steady_clock::now() - periodStart < std::chrono::seconds(5))
        {
            touchTest.touchDown(swipeId, swipeStart);
            for (int step = 1; step <= 20; ++step)
            {
                float t = static_cast<float>(step) / 20.0f;
                Vector2 curPos{
                    swipeStart.x + (swipeEnd.x - swipeStart.x) * t,
                    swipeStart.y + (swipeEnd.y - swipeStart.y) * t
                };
                touchTest.touchMove(swipeId, curPos);
                if (!waitFor(10)) break;
            }
            touchTest.touchUp(swipeId);

            if (!waitFor(100)) break;

            touchTest.touchDown(tapId, tapPos);
            if (!waitFor(80)) break;
            touchTest.touchUp(tapId);

            if (!waitFor(120)) break;
        }

        if (!waitFor(2000)) break;
    }

    close(signalFd);
    return touchTest.isReady() ? 0 : 1;
}

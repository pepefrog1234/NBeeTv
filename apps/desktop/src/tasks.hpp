// 執行緒之間交接工作用的兩樣東西，對應 macOS 版的 DispatchQueue：
//   MainQueue  別的執行緒把「回到主執行緒要做的事」放進來，主迴圈每一圈取出來做（DispatchQueue.main.async）。
//   Worker     一條自己的執行緒，照放進來的順序一件一件做（序列佇列）。
// 介面的狀態（App）只在主執行緒上讀寫；花時間的事（解調、影像編碼、PTT、縮圖）各自丟到一個 Worker。
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace nbtvgui {

/// 程式啟動後經過的秒數（不受系統時鐘調整影響）。
inline double uptime_seconds() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

class MainQueue {
public:
    static MainQueue& shared() {
        static MainQueue queue;
        return queue;
    }

    void post(std::function<void()> job) {
        std::function<void()> waker;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            jobs_.push_back(std::move(job));
            waker = waker_;
        }
        if (waker) waker();
    }

    /// 主執行緒呼叫：把目前排著的工作做完。做的過程中新放進來的留到下一次。
    void drain() {
        std::deque<std::function<void()>> jobs;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            jobs.swap(jobs_);
        }
        for (auto& job : jobs) job();
    }

    /// 有新工作時用它叫醒正在等事件的主迴圈。
    void set_waker(std::function<void()> waker) {
        std::lock_guard<std::mutex> lock(mutex_);
        waker_ = std::move(waker);
    }

private:
    std::mutex mutex_;
    std::deque<std::function<void()>> jobs_;
    std::function<void()> waker_;
};

inline void on_main(std::function<void()> job) { MainQueue::shared().post(std::move(job)); }

class Worker {
public:
    Worker() : thread_([this] { run(); }) {}
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    /// 做完已經排進來的工作才結束。
    ~Worker() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    void post(std::function<void()> job) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            jobs_.push_back(std::move(job));
        }
        wake_.notify_one();
    }

    /// 排進去並等它做完（前面排著的也都做完了）。不可以在這條 Worker 自己的執行緒上呼叫。
    void sync(std::function<void()> job) {
        std::promise<void> done;
        std::future<void> finished = done.get_future();
        post([&job, &done] {
            job();
            done.set_value();
        });
        finished.wait();
    }

private:
    void run() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
                if (jobs_.empty()) return;
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            job();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> jobs_;
    bool stopping_ = false;
    std::thread thread_;
};

/// app 結束時的期限。電台已經收好（輸出停了、PTT 放開了）、設定也存好之後，剩下的收尾（等各條執行緒做完、關檔案）
/// 最多等這麼久；超過就直接結束行程。
/// 為什麼要有：讀檔的那一邊可能卡在系統裡回不來（檔案在斷了線的網路磁碟、還沒下載回來的雲端資料夾上）。照規矩等它的話，
/// 視窗關不掉，或是視窗沒了、行程卻留在背景握著音效卡與序列埠，下一次開 app 就打不開裝置。
/// saving：排著或正在做的存檔工作有幾件（App::saving_jobs）。有存檔在做的時候不算時間——存影片要等 ffmpeg 編完，
/// 不可以切掉；做完之後才開始算。
/// 用法：電台收好之後造一個，收尾做完讓它解構（期限就取消了）。
class ExitDeadline {
public:
    ExitDeadline(double seconds, std::shared_ptr<std::atomic<int>> saving, std::function<void()> before_exit = {})
        : seconds_(seconds), saving_(std::move(saving)), before_exit_(std::move(before_exit)), thread_([this] { watch(); }) {}
    ~ExitDeadline() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
        }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    ExitDeadline(const ExitDeadline&) = delete;
    ExitDeadline& operator=(const ExitDeadline&) = delete;

private:
    void watch() {
        std::unique_lock<std::mutex> lock(mutex_);
        double since = uptime_seconds();
        while (!done_) {
            wake_.wait_for(lock, std::chrono::milliseconds(50));
            if (done_) return;
            const double now = uptime_seconds();
            if (saving_ && saving_->load() > 0) since = now;   // 還有存檔的工作：等它，做完才開始算
            if (now - since < seconds_) continue;
            if (before_exit_) before_exit_();
            std::fflush(nullptr);
            std::_Exit(0);
        }
    }

    const double seconds_;
    const std::shared_ptr<std::atomic<int>> saving_;
    const std::function<void()> before_exit_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool done_ = false;
    std::thread thread_;   // 宣告在最後：上面的都準備好了才開始看
};

}  // namespace nbtvgui

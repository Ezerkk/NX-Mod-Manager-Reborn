/**
 * ThreadPool - 通用线程池
 *
 * Uses pthread workers with explicit 512 KB stack size on Nintendo Switch
 * (devkitA64/libnx std::thread defaults to only 128 KB, which can overflow
 * during libcurl TLS + stb_image JPEG + libarchive RAR5/7z decompression).
 */

#pragma once

#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <queue>
#include <stop_token>
#include <switch.h>
#include <vector>

/** @brief RAII 可等待任务句柄，析构时自动等待任务完成 */
struct WaitableTask {
    WaitableTask() = default;
    ~WaitableTask() { wait(); }
    WaitableTask(WaitableTask&&) = default;

    WaitableTask& operator=(WaitableTask&& other) noexcept {
        wait();
        m_future = std::move(other.m_future);
        return *this;
    }

    WaitableTask(const WaitableTask&) = delete;
    WaitableTask& operator=(const WaitableTask&) = delete;

    void wait() { if (m_future.valid()) m_future.wait(); }

private:
    friend class ThreadPool;
    explicit WaitableTask(std::future<void> f) : m_future(std::move(f)) {}
    std::future<void> m_future;
};

/** @brief 固定工作线程数量的通用线程池（显式 512 KB 栈大小） */
class ThreadPool {
public:
    static constexpr size_t WORKER_STACK_SIZE = 512 * 1024; // 512 KB per worker

    static ThreadPool& instance() {
        static ThreadPool pool([] {
            AppletType at = appletGetAppletType();
            bool fullRam = (at == AppletType_Application || at == AppletType_SystemApplication);
            return fullRam ? 4 : 3;
        }());
        return pool;
    }

    explicit ThreadPool(int workerCount = 3) {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, WORKER_STACK_SIZE);

        for (int i = 0; i < workerCount; i++) {
            pthread_t tid{};
            if (pthread_create(&tid, &attr, &ThreadPool::threadEntry, this) == 0) {
                m_workers.push_back(tid);
            }
        }
        pthread_attr_destroy(&attr);
    }

    /** @brief Explicitly stop, discard unstarted queued jobs, and join all worker threads */
    void shutdown() {
        std::vector<std::shared_ptr<std::promise<void>>> cancelledPromises;
        std::vector<pthread_t> workersToJoin;
        {
            std::lock_guard lock(m_mutex);
            if (m_shutdown) return;
            m_shutdown = true;
            while (!m_queue.empty()) {
                if (m_queue.front().promise) {
                    cancelledPromises.push_back(std::move(m_queue.front().promise));
                }
                m_queue.pop();
            }
            workersToJoin.swap(m_workers);
        }
        for (auto& p : cancelledPromises) {
            p->set_value();
        }
        m_cv.notify_all();
        for (pthread_t tid : workersToJoin) {
            pthread_join(tid, nullptr);
        }
    }

    ~ThreadPool() {
        shutdown();
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    void submit(std::function<void(std::stop_token)> task, std::stop_token token = {}) {
        {
            std::lock_guard lock(m_mutex);
            if (m_shutdown) return;
            m_queue.push({std::move(task), token, nullptr});
        }
        m_cv.notify_one();
    }

    [[nodiscard]]
    WaitableTask submitWaitable(std::function<void(std::stop_token)> task, std::stop_token token = {}) {
        auto promise = std::make_shared<std::promise<void>>();
        auto future = promise->get_future();
        {
            std::lock_guard lock(m_mutex);
            if (m_shutdown) { promise->set_value(); return WaitableTask(std::move(future)); }
            m_queue.push({std::move(task), token, promise});
        }
        m_cv.notify_one();
        return WaitableTask(std::move(future));
    }

private:
    struct Job {
        std::function<void(std::stop_token)> task;
        std::stop_token token;
        std::shared_ptr<std::promise<void>> promise;
    };

    static void* threadEntry(void* arg) {
        static_cast<ThreadPool*>(arg)->workerLoop();
        return nullptr;
    }

    void workerLoop() {
        while (true) {
            Job job;
            {
                std::unique_lock lock(m_mutex);
                m_cv.wait(lock, [this] { return m_shutdown || !m_queue.empty(); });
                if (m_shutdown) return;
                job = std::move(m_queue.front());
                m_queue.pop();
            }
            if (job.task) job.task(job.token);
            if (job.promise) job.promise->set_value();
        }
    }

    std::vector<pthread_t> m_workers;
    std::queue<Job> m_queue;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_shutdown = false;
};

#pragma once

#include <atomic>
#include <concepts>
#include <future>
#include <memory>
#include <queue>
#include <vector>

#include <functional>

#include <condition_variable>
#include <mutex>
#include <thread>

#ifdef _WIN32
#define NOMINMAX
#define NOGDI
#include <windows.h>
#endif

using Job = std::function<void()>;
class ThreadPool {
  public:
    ThreadPool(int n) {
        if (n == 0)
            throw std::runtime_error("Thread pool thread count is 0!");

        for (int i = 0; i < n; ++i)
            m_threads.emplace_back(std::thread(&ThreadPool::loop, this));
    }
    ~ThreadPool() { stop(); }

    void add(Job&& job) {
        // clang-format off
        {
            std::unique_lock lock(m_mutex);
            m_jobs.push(std::move(job));
        }
        m_cv.notify_one();  // Notifying only one because only one job is added so
                            // only one thread can be working on it?
        // clang-format on
    }

    /// @brief Queues a job that workers take before any job added with add().
    void addUrgent(Job&& job) {
        {
            std::unique_lock lock(m_mutex);
            m_urgentJobs.push(std::move(job));
        }
        m_cv.notify_one();
    }

    std::future<void> addBatch(std::vector<Job> batch) {
        auto promise = std::make_shared<std::promise<void>>();
        auto remainingJobs = std::make_shared<std::atomic<size_t>>(batch.size());
        std::future<void> future = promise->get_future();

        for (const auto& job : batch) {
            add([job = std::move(job), promise, remainingJobs]() {
                job();

                if (remainingJobs->fetch_sub(1) == 1) {
                    promise->set_value();
                }
            });
        }

        if (batch.size() == 0) {
            promise->set_value();
        }

        return future;
    }

    void stop() {
        {
            std::unique_lock lock(m_mutex);
            m_terminate = true;
        }
        m_cv.notify_all();

        for (auto& t : m_threads) {
            t.join();
        }
        m_threads.clear();
    }

    /// @brief Lets workers take queued jobs again after pause().
    void resume() {
        {
            std::unique_lock lock(m_mutex);
            m_pause = false;
        }
        m_cv.notify_all();
    }

    /// @brief Workers finish their current job but take no new ones until resume().
    void pause() {
        std::unique_lock lock(m_mutex);
        m_pause = true;
    }

  private:
    void loop() {
#ifdef _WIN32
        SetThreadDescription(GetCurrentThread(), L"ThreadPool");
#endif
        while (true) {
            Job job;
            {
                std::unique_lock lock(m_mutex);
                m_cv.wait(lock, [this] {
                    return m_terminate || (!m_pause && (!m_urgentJobs.empty() || !m_jobs.empty()));
                });

                if (m_terminate) {
                    break;
                }

                std::queue<Job>& jobs = m_urgentJobs.empty() ? m_jobs : m_urgentJobs;
                job = std::move(jobs.front());
                jobs.pop();
            }
            job();
        }
    }
    bool m_terminate = false;
    bool m_pause = false;
    std::condition_variable m_cv;
    std::mutex m_mutex;

    std::vector<std::thread> m_threads;
    std::queue<Job> m_jobs;
    std::queue<Job> m_urgentJobs;
};
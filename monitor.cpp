#include <chrono>
#include <condition_variable>
#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

class Event {
public:
    Event(int number, std::string data)
        : number(number), data(std::move(data)) {}

    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;

    const int number;
    const std::string data;
};

class Monitor {
public:
    void provide(std::unique_ptr<Event> event) {
        std::unique_lock<std::mutex> lock(mutex_);
        // Поставщик ждёт, пока освободится место для нового события.
        changed_.wait(lock, [this] { return !pending_; });

        pending_ = std::move(event);
        std::cout << "Поставщик: отправил событие №" << pending_->number
                  << std::endl;

        lock.unlock();
        changed_.notify_one();
    }

    bool consume() {
        std::unique_lock<std::mutex> lock(mutex_);
        // Состояние проверяется при входе и после каждого пробуждения.
        changed_.wait(lock, [this] { return pending_ || stopping_; });

        // При завершении сначала обрабатываем оставшееся событие.
        if (!pending_) {
            return false;
        }

        auto event = std::move(pending_);
        std::cout << "Потребитель: обработал событие №" << event->number
                  << " (" << event->data << ")" << std::endl;

        lock.unlock();
        changed_.notify_one();
        return true;
    }

    void close() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    // Непустой указатель означает, что событие готово.
    std::unique_ptr<Event> pending_;
    bool stopping_ = false;
};

int main() try {
    constexpr int eventCount = 5;
    constexpr auto eventDelay = std::chrono::seconds(1);
    Monitor monitor;
    std::exception_ptr producerError;

    std::thread consumer([&monitor] {
        while (monitor.consume()) {
            // consume() ждёт и обрабатывает одно событие.
        }
    });

    std::thread producer;
    try {
        producer = std::thread([&] {
            try {
                for (int number = 1; number <= eventCount; ++number) {
                    std::this_thread::sleep_for(eventDelay);
                    monitor.provide(std::make_unique<Event>(number, "Данные события"));
                }
            } catch (...) {
                producerError = std::current_exception();
            }
            monitor.close();
        });
    } catch (...) {
        // Если второй поток создать не удалось, будим и завершаем первый.
        monitor.close();
        consumer.join();
        throw;
    }

    producer.join();
    consumer.join();

    if (producerError) {
        std::rethrow_exception(producerError);
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << "Ошибка: " << error.what() << std::endl;
    return 1;
}

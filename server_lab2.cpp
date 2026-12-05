#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#else
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

constexpr int default_port = 8080;
constexpr int backlog = 16;

#ifdef _WIN32
using SocketFd = SOCKET;
constexpr SocketFd invalid_socket = INVALID_SOCKET;
int socket_error() { return WSAGetLastError(); }
void close_socket(SocketFd fd) { closesocket(fd); }
bool can_retry(int error) { return error == WSAEINTR || error == WSAEWOULDBLOCK; }
constexpr int aborted_connection = WSAECONNABORTED;
constexpr int address_option = SO_EXCLUSIVEADDRUSE;
#else
using SocketFd = int;
constexpr SocketFd invalid_socket = -1;
int socket_error() { return errno; }
void close_socket(SocketFd fd) { close(fd); }
bool can_retry(int error) { return error == EINTR || error == EAGAIN || error == EWOULDBLOCK; }
constexpr int aborted_connection = ECONNABORTED;
constexpr int address_option = SO_REUSEADDR;
#endif

[[noreturn]] void fail(const char* operation, int error)
{
    throw std::runtime_error(std::string(operation) + " (код " + std::to_string(error) + ")");
}

class Socket {
public:
    explicit Socket(SocketFd fd = invalid_socket) : fd_(fd) {}
    ~Socket() { reset(); }

    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    Socket(Socket&& other) noexcept : fd_(std::exchange(other.fd_, invalid_socket)) {}

    Socket& operator=(Socket&& other) noexcept
    {
        reset();
        fd_ = std::exchange(other.fd_, invalid_socket);
        return *this;
    }

    SocketFd get() const { return fd_; }
    bool valid() const { return fd_ != invalid_socket; }

    void reset()
    {
        if (valid()) {
            close_socket(std::exchange(fd_, invalid_socket));
        }
    }

private:
    SocketFd fd_;
};

Socket open_listener(unsigned short port)
{
    Socket server(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (!server.valid()) {
        fail("socket", socket_error());
    }

    const int enabled = 1;
    const auto* option = reinterpret_cast<const char*>(&enabled);
    if (setsockopt(server.get(), SOL_SOCKET, address_option, option, sizeof(enabled)) != 0) {
        fail("setsockopt", socket_error());
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (bind(server.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        fail("bind", socket_error());
    }
    if (listen(server.get(), backlog) != 0) {
        fail("listen", socket_error());
    }
    return server;
}

template <typename Configure>
void accept_client(const Socket& server, Socket& client, Configure configure)
{
    Socket incoming(accept(server.get(), nullptr, nullptr));
    if (!incoming.valid()) {
        const int error = socket_error();
        if (!can_retry(error) && error != aborted_connection) {
            fail("accept", error);
        }
        return;
    }

    const auto fd = incoming.get();
    if (client.valid()) {
        incoming.reset();
        std::cout << "Новое подключение (fd=" << fd << "). Лишнее подключение закрыто."
                  << std::endl;
    } else if (configure(fd)) {
        client = std::move(incoming);
        std::cout << "Новое подключение (fd=" << fd << "). Клиент принят." << std::endl;
    }
}

enum class Receive { data, retry, closed };

Receive receive(const Socket& client)
{
    char buffer[4096];
    const auto bytes = recv(client.get(), buffer, sizeof(buffer), 0);
    if (bytes > 0) {
        std::cout << "Получено байт: " << bytes << '.' << std::endl;
        return Receive::data;
    }
    if (bytes < 0) {
        const int error = socket_error();
        if (can_retry(error)) {
            return Receive::retry;
        }
        std::cerr << "recv (код " << error << ')' << std::endl;
    }
    return Receive::closed;
}

void disconnect(Socket& client)
{
    const auto fd = client.get();
    client.reset();
    std::cout << "Клиент отключён (fd=" << fd << ")." << std::endl;
}

void announce(unsigned short port, unsigned long pid)
{
    std::cout << "Сервер слушает 127.0.0.1:" << port << " (PID=" << pid << ")." << std::endl;
}

#ifdef _WIN32

class Winsock {
public:
    Winsock()
    {
        WSADATA data{};
        const int error = WSAStartup(MAKEWORD(2, 2), &data);
        if (error != 0) {
            fail("WSAStartup", error);
        }
    }
    ~Winsock() { WSACleanup(); }
};

class Event {
public:
    explicit Event(bool manual_reset)
        : handle_(CreateEventW(nullptr, manual_reset ? TRUE : FALSE, FALSE, nullptr))
    {
        if (handle_ == nullptr) {
            fail("CreateEventW", static_cast<int>(GetLastError()));
        }
    }
    ~Event() { CloseHandle(handle_); }

    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;

    HANDLE get() const { return handle_; }

private:
    HANDLE handle_;
};

SRWLOCK console_lock = SRWLOCK_INIT;
HANDLE console_break = nullptr;
HANDLE console_stop = nullptr;

BOOL WINAPI handle_console(DWORD type)
{
    if (type != CTRL_BREAK_EVENT && type != CTRL_C_EVENT) {
        return FALSE;
    }

    AcquireSRWLockShared(&console_lock);
    const HANDLE event = type == CTRL_BREAK_EVENT ? console_break : console_stop;
    const BOOL handled = event != nullptr && SetEvent(event) != FALSE;
    ReleaseSRWLockShared(&console_lock);
    return handled;
}

class ConsoleEvents {
public:
    ConsoleEvents()
    {
        AcquireSRWLockExclusive(&console_lock);
        console_break = notification.get();
        console_stop = stop.get();
        ReleaseSRWLockExclusive(&console_lock);

        if (!SetConsoleCtrlHandler(handle_console, TRUE)) {
            const int error = static_cast<int>(GetLastError());
            clear_handles();
            fail("SetConsoleCtrlHandler", error);
        }
    }

    ~ConsoleEvents()
    {
        SetConsoleCtrlHandler(handle_console, FALSE);
        clear_handles();
    }

    const Event notification{false};
    const Event stop{false};

private:
    static void clear_handles()
    {
        // Дожидаемся завершения SetEvent() перед закрытием дескрипторов.
        AcquireSRWLockExclusive(&console_lock);
        console_break = nullptr;
        console_stop = nullptr;
        ReleaseSRWLockExclusive(&console_lock);
    }
};

void watch_socket(SocketFd fd, const Event& event, long mask)
{
    // WSAEventSelect одновременно переводит сокет в неблокирующий режим.
    if (WSAEventSelect(fd, event.get(), mask) != 0) {
        fail("WSAEventSelect", socket_error());
    }
}

WSANETWORKEVENTS take_network_events(const Socket& socket, const Event& event)
{
    WSANETWORKEVENTS events{};
    // Считывание сетевых событий и сброс связанного Event атомарны.
    if (WSAEnumNetworkEvents(socket.get(), event.get(), &events) != 0) {
        fail("WSAEnumNetworkEvents", socket_error());
    }
    return events;
}

bool is_signalled(HANDLE event)
{
    const DWORD result = WaitForSingleObject(event, 0);
    if (result == WAIT_FAILED) {
        fail("WaitForSingleObject", static_cast<int>(GetLastError()));
    }
    return result == WAIT_OBJECT_0;
}

void run_server(unsigned short port)
{
    const Winsock winsock;
    const ConsoleEvents console;
    const Event listener_event{true};
    const Event client_event{true};
    const Socket server = open_listener(port);
    Socket client;
    watch_socket(server.get(), listener_event, FD_ACCEPT);

    const HANDLE events[] = {
        console.stop.get(), console.notification.get(), listener_event.get(), client_event.get()
    };
    bool draining_client = false;
    announce(port, GetCurrentProcessId());

    for (;;) {
        const DWORD event_count = client.valid() ? 4 : 3;
        const DWORD ready = WaitForMultipleObjects(event_count, events, FALSE, INFINITE);
        if (ready == WAIT_FAILED) {
            fail("WaitForMultipleObjects", static_cast<int>(GetLastError()));
        }

        // WaitForMultipleObjects уже сбрасывает выбранное событие консоли.
        if (ready == WAIT_OBJECT_0 || is_signalled(events[0])) {
            return;
        }
        if (ready == WAIT_OBJECT_0 + 1 || is_signalled(events[1])) {
            std::cout << "Получен Ctrl+Break (аналог SIGHUP)." << std::endl;
        }

        // Каждый проход обслуживаем и клиента, и новые подключения.
        if (client.valid() && is_signalled(client_event.get())) {
            const auto network = take_network_events(client, client_event);
            if (network.lNetworkEvents & FD_CLOSE) {
                draining_client = true;
            }
            if (draining_client || (network.lNetworkEvents & FD_READ)) {
                const auto result = receive(client);
                if (result == Receive::closed || (draining_client && result == Receive::retry)) {
                    disconnect(client);
                    draining_client = false;
                } else if (draining_client && !SetEvent(client_event.get())) {
                    // FD_CLOSE больше не придёт. Дочитаем остаток на следующем проходе.
                    fail("SetEvent", static_cast<int>(GetLastError()));
                }
            }
        }
        if (is_signalled(listener_event.get())) {
            const auto network = take_network_events(server, listener_event);
            if (network.lNetworkEvents & FD_ACCEPT) {
                if (network.iErrorCode[FD_ACCEPT_BIT] != 0) {
                    fail("FD_ACCEPT", network.iErrorCode[FD_ACCEPT_BIT]);
                }
                accept_client(server, client, [&](SocketFd fd) {
                    if (!ResetEvent(client_event.get())) {
                        fail("ResetEvent", static_cast<int>(GetLastError()));
                    }
                    watch_socket(fd, client_event, FD_READ | FD_CLOSE);
                    return true;
                });
            }
        }
    }
}

#else

volatile sig_atomic_t hup_received = 0;
volatile sig_atomic_t stop_requested = 0;

void handle_signal(int signal_number)
{
    if (signal_number == SIGHUP) {
        hup_received = 1;
    } else {
        stop_requested = 1;
    }
}

sigset_t prepare_signals()
{
    const int signals[] = {SIGHUP, SIGINT, SIGTERM};
    sigset_t blocked{};
    sigset_t wait_mask{};
    if (sigemptyset(&blocked) == -1) {
        fail("sigemptyset", errno);
    }
    for (int signal_number : signals) {
        if (sigaddset(&blocked, signal_number) == -1) {
            fail("sigaddset", errno);
        }
    }

    // В основном цикле обработчики выполняются только во время pselect().
    if (sigprocmask(SIG_BLOCK, &blocked, &wait_mask) == -1) {
        fail("sigprocmask", errno);
    }
    struct sigaction action{};
    action.sa_handler = handle_signal;
    if (sigemptyset(&action.sa_mask) == -1) {
        fail("sigemptyset", errno);
    }
    for (int signal_number : signals) {
        if (sigaction(signal_number, &action, nullptr) == -1) {
            fail("sigaction", errno);
        }
        if (sigdelset(&wait_mask, signal_number) == -1) {
            fail("sigdelset", errno);
        }
    }
    return wait_mask;
}

void set_nonblocking(SocketFd fd)
{
    const int flags = fcntl(fd, F_GETFL);
    if (flags == -1 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
        fail("fcntl", errno);
    }
}

void run_server(unsigned short port)
{
    const sigset_t wait_mask = prepare_signals();
    const Socket server = open_listener(port);
    if (server.get() >= FD_SETSIZE) {
        throw std::runtime_error("Дескриптор сервера вне диапазона fd_set.");
    }
    set_nonblocking(server.get());

    Socket client;
    const timespec no_wait{};
    announce(port, static_cast<unsigned long>(getpid()));

    for (;;) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(server.get(), &readable);
        if (client.valid()) {
            FD_SET(client.get(), &readable);
        }

        const int max_fd = server.get() > client.get() ? server.get() : client.get();
        const int ready = pselect(max_fd + 1, &readable, nullptr, nullptr, nullptr, &wait_mask);
        if (ready == -1 && errno != EINTR) {
            fail("pselect", errno);
        }

        // Готовность сокетов не должна надолго откладывать доставку сигнала.
        if (ready > 0 && pselect(0, nullptr, nullptr, nullptr, &no_wait, &wait_mask) == -1 &&
            errno != EINTR) {
            fail("pselect", errno);
        }
        if (hup_received) {
            hup_received = 0;
            std::cout << "Получен сигнал SIGHUP." << std::endl;
        }
        if (stop_requested) {
            return;
        }
        if (ready <= 0) {
            continue;
        }

        if (client.valid() && FD_ISSET(client.get(), &readable) &&
            receive(client) == Receive::closed) {
            disconnect(client);
        }
        if (FD_ISSET(server.get(), &readable)) {
            accept_client(server, client, [](SocketFd fd) {
                if (fd >= FD_SETSIZE) {
                    std::cerr << "Новое подключение закрыто: дескриптор вне диапазона fd_set."
                              << std::endl;
                    return false;
                }
                set_nonblocking(fd);
                return true;
            });
        }
    }
}

#endif
} // namespace

int main(int argc, char* argv[])
{
    long port = default_port;
    if (argc == 2) {
        char* end = nullptr;
        errno = 0;
        port = std::strtol(argv[1], &end, 10);
        if (errno == ERANGE || end == argv[1] || *end != '\0' || port < 1 || port > 65535) {
            std::cerr << "Укажи порт от 1 до 65535." << std::endl;
            return EXIT_FAILURE;
        }
    } else if (argc != 1) {
        std::cerr << "Запуск: " << argv[0] << " [порт]" << std::endl;
        return EXIT_FAILURE;
    }

    try {
        run_server(static_cast<unsigned short>(port));
        std::cout << "Сервер остановлен." << std::endl;
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << "Ошибка: " << error.what() << std::endl;
        return EXIT_FAILURE;
    }
}

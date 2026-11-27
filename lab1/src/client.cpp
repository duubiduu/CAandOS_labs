#include "protocol.hpp"
#include "unique_fd.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace {

volatile sig_atomic_t g_stop = 0;

void handle_signal(int /*sig*/) noexcept {
    g_stop = 1;
}

bool setup_signals() {
    struct sigaction sa_stop{};
    sa_stop.sa_handler = handle_signal;
    sigemptyset(&sa_stop.sa_mask);
    sa_stop.sa_flags = 0;

    if (::sigaction(SIGINT, &sa_stop, nullptr) < 0 ||
        ::sigaction(SIGTERM, &sa_stop, nullptr) < 0) {
        std::cerr << "[FATAL] sigaction(): " << chat::errno_string(errno) << "\n";
        return false;
    }

    struct sigaction sa_ign{};
    sa_ign.sa_handler = SIG_IGN;
    sigemptyset(&sa_ign.sa_mask);
    sa_ign.sa_flags = 0;
    if (::sigaction(SIGPIPE, &sa_ign, nullptr) < 0) {
        std::cerr << "[FATAL] sigaction(SIGPIPE): " << chat::errno_string(errno) << "\n";
        return false;
    }
    return true;
}

// Состояния П1 (клиент) по диаграмме:
// 1. созд. запроса -> 2. ожидает ответ -> 3. читает ответ -> 1. созд. запроса
//                                            └-> 4. обработка ошибок -> 1. созд. запроса
enum class ClientState {
    CREATE_REQUEST, // 1. созд. запроса
    WAIT_RESPONSE,  // 2. ожидает ответ
    READ_RESPONSE,  // 3. читает ответ
    HANDLE_ERROR    // 4. обработка ошибок
};

const char* state_name(ClientState st) {
    switch (st) {
        case ClientState::CREATE_REQUEST: return "1. CREATE_REQUEST (созд. запроса)";
        case ClientState::WAIT_RESPONSE:  return "2. WAIT_RESPONSE (ожидает ответ)";
        case ClientState::READ_RESPONSE:  return "3. READ_RESPONSE (читает ответ)";
        case ClientState::HANDLE_ERROR:   return "4. HANDLE_ERROR (обработка ошибок)";
    }
    return "UNKNOWN";
}

bool is_valid_transition(ClientState from, ClientState to) {
    if (from == to) {
        return true;
    }
    switch (from) {
        case ClientState::CREATE_REQUEST:
            return to == ClientState::WAIT_RESPONSE || to == ClientState::HANDLE_ERROR;
        case ClientState::WAIT_RESPONSE:
            return to == ClientState::READ_RESPONSE || to == ClientState::HANDLE_ERROR;
        case ClientState::READ_RESPONSE:
            return to == ClientState::CREATE_REQUEST || to == ClientState::HANDLE_ERROR;
        case ClientState::HANDLE_ERROR:
            return to == ClientState::CREATE_REQUEST;
    }
    return false;
}

enum class PendingOp {
    NONE,
    HELLO,
    PING,
    MSG,
    HISTORY,
    QUIT
};

class ChatClient {
public:
    ChatClient(std::string host, uint16_t port, std::string nick, bool debug_fsm)
        : host_(std::move(host)), port_(port), nick_(std::move(nick)), debug_fsm_(debug_fsm) {}

    bool connect_to_server() {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;

        addrinfo* res = nullptr;
        std::string port_str = std::to_string(port_);
        int gai = ::getaddrinfo(host_.c_str(), port_str.c_str(), &hints, &res);
        if (gai != 0) {
            handle_error("getaddrinfo(" + host_ + "): " + ::gai_strerror(gai), true);
            return false;
        }

        std::string last_err = "не удалось подключиться";
        bool connected = false;

        for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
            UniqueFd fd(::socket(p->ai_family, p->ai_socktype, p->ai_protocol));
            if (!fd.valid()) {
                last_err = "socket(): " + chat::errno_string(errno);
                continue;
            }
            if (!chat::set_nonblocking(fd.get())) {
                last_err = "fcntl(O_NONBLOCK): " + chat::errno_string(errno);
                continue;
            }

            int rc = ::connect(fd.get(), p->ai_addr, p->ai_addrlen);
            if (rc == 0) {
                sock_ = std::move(fd);
                connected = true;
                break;
            }
            if (errno != EINPROGRESS) {
                last_err = "connect(): " + chat::errno_string(errno);
                continue;
            }

            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (true) {
                auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    last_err = "таймаут подключения (5 с)";
                    break;
                }
                int wait_ms = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()
                );
                pollfd pfd{fd.get(), POLLOUT, 0};
                int pr = ::poll(&pfd, 1, wait_ms > 0 ? wait_ms : 1);
                if (pr < 0) {
                    if (errno == EINTR) {
                        if (g_stop) {
                            last_err = "прервано сигналом";
                            break;
                        }
                        continue;
                    }
                    last_err = "poll(connect): " + chat::errno_string(errno);
                    break;
                }
                if (pr == 0) {
                    last_err = "таймаут подключения (5 с)";
                    break;
                }
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (::getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &so_err, &len) < 0 || so_err != 0) {
                    last_err = "подключение отклонено: " + chat::errno_string(so_err != 0 ? so_err : errno);
                    break;
                }
                sock_ = std::move(fd);
                connected = true;
                break;
            }

            if (connected) {
                break;
            }
        }

        ::freeaddrinfo(res);

        if (!connected) {
            handle_error(host_ + ":" + port_str + " — " + last_err, true);
            return false;
        }

        send_request(PendingOp::HELLO, "HELLO " + nick_);
        return running_;
    }

    int run() {
        while (!g_stop && running_) {
            std::vector<pollfd> pfds;

            pollfd sock_pfd{};
            sock_pfd.fd = sock_.get();
            sock_pfd.events = POLLIN;
            if (!write_buf_.empty()) {
                sock_pfd.events |= POLLOUT;
            }
            pfds.push_back(sock_pfd);

            bool watch_stdin = (authenticated_ && !stdin_eof_ && state_ == ClientState::CREATE_REQUEST);
            if (watch_stdin) {
                pollfd in_pfd{};
                in_pfd.fd = STDIN_FILENO;
                in_pfd.events = POLLIN;
                pfds.push_back(in_pfd);
            }

            int ready = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 500);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                handle_error("poll(): " + chat::errno_string(errno), true);
                break;
            }

            if (ready > 0) {
                handle_socket_events(pfds[0].revents);
                if (running_ && watch_stdin && pfds.size() > 1 && pfds[1].revents != 0 &&
                    state_ == ClientState::CREATE_REQUEST) {
                    handle_stdin_events(pfds[1].revents);
                }
            }

            if (running_) {
                check_timeouts();
            }
        }

        if (g_stop && running_) {
            std::cout << "\n[INFO] Завершение по сигналу...\n" << std::flush;
            if (sock_.valid()) {
                const std::string quit_cmd = "QUIT\n";
                ::send(sock_.get(), quit_cmd.data(), quit_cmd.size(), 0);
            }
        }

        sock_.reset();
        return fatal_error_ ? 1 : 0;
    }

private:
    void transition(ClientState next) {
        if (!is_valid_transition(state_, next)) {
            std::cerr << "[FSM ERROR П1] Недопустимый переход " << state_name(state_)
                      << " -> " << state_name(next) << "\n";
            state_ = ClientState::HANDLE_ERROR;
            fatal_error_ = true;
            running_ = false;
            return;
        }
        if (debug_fsm_ && state_ != next) {
            std::cout << "[FSM П1] " << state_name(state_) << " -> " << state_name(next) << "\n";
        }
        state_ = next;
        state_entered_at_ = std::chrono::steady_clock::now();
    }

    void handle_error(const std::string& message, bool fatal) {
        transition(ClientState::HANDLE_ERROR);
        std::cerr << "[ОШИБКА] " << message << "\n";
        pending_op_ = PendingOp::NONE;

        if (fatal) {
            fatal_error_ = true;
            running_ = false;
        } else {
            transition(ClientState::CREATE_REQUEST);
            process_pending_stdin();
        }
    }

    void send_request(PendingOp op, const std::string& line) {
        pending_op_ = op;
        write_buf_.append(line);
        write_buf_.push_back('\n');
        transition(ClientState::WAIT_RESPONSE);
        write_to_server();
    }

    void print_help() const {
        std::cout << "Команды:\n"
                  << "  /ping         - отправить PING и измерить время ответа PONG\n"
                  << "  /history [N]  - получить историю переписки (последние N сообщений)\n"
                  << "  /help         - показать справку\n"
                  << "  /quit         - корректно выйти из чата\n"
                  << "  <текст>       - отправить сообщение всем участникам\n"
                  << std::flush;
    }

    void handle_socket_events(short revents) {
        if (revents & (POLLERR | POLLNVAL)) {
            handle_error("Ошибка сокета при обмене с сервером", true);
            return;
        }

        if (revents & POLLIN) {
            read_from_server();
        }

        if (running_ && (revents & POLLOUT)) {
            write_to_server();
        }

        if (running_ && (revents & POLLHUP) && !(revents & POLLIN)) {
            if (pending_op_ == PendingOp::QUIT) {
                running_ = false;
            } else {
                handle_error("Сервер неожиданно закрыл соединение", true);
            }
        }
    }

    void drain_server_lines() {
        while (running_) {
            std::size_t nl = read_buf_.find('\n');
            if (nl == std::string::npos) {
                break;
            }
            std::string line = chat::trim(read_buf_.substr(0, nl));
            read_buf_.erase(0, nl + 1);
            if (!line.empty()) {
                process_server_line(line);
            }
        }
    }

    void read_from_server() {
        char buf[2048];
        bool server_eof = false;

        while (running_) {
            ssize_t n = ::recv(sock_.get(), buf, sizeof(buf), 0);
            if (n > 0) {
                read_buf_.append(buf, static_cast<std::size_t>(n));
                // Разбираем завершённые строки сразу после каждого чтения,
                // чтобы поток большой истории (>64 КиБ) не переполнял буфер приёма.
                drain_server_lines();
                if (!running_) {
                    return;
                }
                if (read_buf_.size() > chat::kMaxBufferSize) {
                    handle_error("Слишком длинная незавершённая строка от сервера", true);
                    return;
                }
            } else if (n == 0) {
                server_eof = true;
                break;
            } else {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                handle_error("recv(): " + chat::errno_string(errno), true);
                return;
            }
        }

        drain_server_lines();

        if (running_ && server_eof) {
            if (pending_op_ == PendingOp::QUIT) {
                running_ = false;
            } else {
                handle_error("Сервер неожиданно закрыл соединение", true);
            }
        }
    }

    void write_to_server() {
        while (!write_buf_.empty()) {
            ssize_t n = ::send(sock_.get(), write_buf_.data(), write_buf_.size(), 0);
            if (n > 0) {
                write_buf_.erase(0, static_cast<std::size_t>(n));
            } else if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                handle_error("send(): " + chat::errno_string(errno), true);
                return;
            }
        }
    }

    void process_server_line(const std::string& line) {
        std::string cmd;
        std::string arg;
        std::size_t sp = line.find(' ');
        if (sp == std::string::npos) {
            cmd = line;
        } else {
            cmd = line.substr(0, sp);
            arg = line.substr(sp + 1);
        }

        // Асинхронные широковещательные события чата
        if (authenticated_ && cmd == "CHAT") {
            std::cout << arg << "\n" << std::flush;
            return;
        }
        if (authenticated_ && cmd == "SYS") {
            std::cout << "[СИСТЕМА] " << arg << "\n" << std::flush;
            return;
        }

        if (state_ == ClientState::WAIT_RESPONSE) {
            transition(ClientState::READ_RESPONSE);
        } else if (state_ != ClientState::READ_RESPONSE) {
            handle_error("Неожиданное сообщение сервера: " + line, false);
            return;
        }

        if (cmd == "ERR") {
            bool fatal = (pending_op_ == PendingOp::HELLO || pending_op_ == PendingOp::QUIT);
            handle_error("Сервер отклонил запрос (" + arg + ")", fatal);
            return;
        }

        switch (pending_op_) {
            case PendingOp::HELLO:
                if (cmd == "WELCOME") {
                    authenticated_ = true;
                    pending_op_ = PendingOp::NONE;
                    std::cout << "[OK] Подключено к " << host_ << ":" << port_
                              << " как '" << arg << "'.\n" << std::flush;
                    print_help();
                    transition(ClientState::CREATE_REQUEST);
                    process_pending_stdin();
                } else {
                    handle_error("Ожидался WELCOME, получено: " + line, true);
                }
                break;

            case PendingOp::PING:
                if (cmd == "PONG") {
                    auto elapsed = std::chrono::steady_clock::now() - ping_sent_at_;
                    double ms = std::chrono::duration<double, std::milli>(elapsed).count();
                    std::cout << "[PONG] Ответ получен за " << std::fixed
                              << std::setprecision(2) << ms << " мс\n" << std::flush;
                    pending_op_ = PendingOp::NONE;
                    transition(ClientState::CREATE_REQUEST);
                    process_pending_stdin();
                } else {
                    handle_error("Ожидался PONG, получено: " + line, true);
                }
                break;

            case PendingOp::MSG:
                if (cmd == "OK") {
                    pending_op_ = PendingOp::NONE;
                    transition(ClientState::CREATE_REQUEST);
                    process_pending_stdin();
                } else if (cmd == "OK_WARN") {
                    handle_error("Сообщение доставлено, но не сохранено на диск (" + arg + ")", false);
                } else {
                    handle_error("Ожидался OK, получено: " + line, true);
                }
                break;

            case PendingOp::HISTORY:
                if (cmd == "HISTORY_BEGIN") {
                    std::cout << "--- История переписки (" << arg << " сообщ.) ---\n" << std::flush;
                    state_entered_at_ = std::chrono::steady_clock::now();
                } else if (cmd == "HISTORY_ITEM") {
                    std::cout << "  " << arg << "\n";
                    state_entered_at_ = std::chrono::steady_clock::now();
                } else if (cmd == "HISTORY_END") {
                    std::cout << "--- Конец истории ---\n" << std::flush;
                    pending_op_ = PendingOp::NONE;
                    transition(ClientState::CREATE_REQUEST);
                    process_pending_stdin();
                } else {
                    handle_error("Неожиданный ответ истории: " + line, true);
                }
                break;

            case PendingOp::QUIT:
                if (cmd == "BYE") {
                    std::cout << "[INFO] Отключение подтверждено сервером.\n" << std::flush;
                    pending_op_ = PendingOp::NONE;
                    running_ = false;
                } else {
                    handle_error("Ожидался BYE, получено: " + line, true);
                }
                break;

            case PendingOp::NONE:
                handle_error("Неожиданный ответ без активного запроса: " + line, false);
                break;
        }
    }

    void handle_stdin_events(short revents) {
        if (revents & (POLLIN | POLLHUP)) {
            char buf[1024];
            ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) {
                stdin_buf_.append(buf, static_cast<std::size_t>(n));
            } else if (n == 0) {
                if (!stdin_buf_.empty()) {
                    stdin_buf_.push_back('\n');
                }
                stdin_eof_ = true;
            } else if (errno != EINTR && errno != EAGAIN) {
                handle_error("read(stdin): " + chat::errno_string(errno), false);
                stdin_eof_ = true;
            }
            process_pending_stdin();
        }
    }

    void process_pending_stdin() {
        if (processing_stdin_) {
            return;
        }
        processing_stdin_ = true;
        while (running_ && state_ == ClientState::CREATE_REQUEST) {
            std::size_t nl = stdin_buf_.find('\n');
            if (nl == std::string::npos) {
                if (stdin_eof_) {
                    send_request(PendingOp::QUIT, "QUIT");
                }
                break;
            }
            std::string line = chat::trim(stdin_buf_.substr(0, nl));
            stdin_buf_.erase(0, nl + 1);
            process_user_input(line);
        }
        processing_stdin_ = false;
    }

    void process_user_input(const std::string& line) {
        if (line.empty()) {
            return;
        }
        if (line.size() > chat::kMaxLineLength - 16) {
            handle_error("Сообщение слишком длинное (макс. " +
                             std::to_string(chat::kMaxLineLength - 16) + " байт)",
                         false);
            return;
        }

        if (line == "/ping") {
            ping_sent_at_ = std::chrono::steady_clock::now();
            send_request(PendingOp::PING, "PING");
        } else if (line == "/quit") {
            send_request(PendingOp::QUIT, "QUIT");
        } else if (line == "/help") {
            print_help();
        } else if (line == "/history" || line.rfind("/history ", 0) == 0) {
            if (line == "/history") {
                send_request(PendingOp::HISTORY, "HISTORY");
            } else {
                std::string arg = chat::trim(line.substr(9));
                std::size_t limit = 0;
                if (!chat::parse_positive_size(arg, limit)) {
                    handle_error("Использование: /history [положительное_число]", false);
                    return;
                }
                send_request(PendingOp::HISTORY, "HISTORY " + std::to_string(limit));
            }
        } else if (line[0] == '/') {
            handle_error("Неизвестная команда '" + line + "'. Введите /help", false);
        } else {
            std::string clean = chat::sanitize_text(line);
            if (clean.empty()) {
                handle_error("Сообщение не содержит печатных символов", false);
                return;
            }
            send_request(PendingOp::MSG, "MSG " + clean);
        }
    }

    void check_timeouts() {
        if (state_ != ClientState::WAIT_RESPONSE && state_ != ClientState::READ_RESPONSE) {
            return;
        }
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - state_entered_at_).count();

        int timeout_sec = (pending_op_ == PendingOp::HISTORY) ? 10 : 5;
        if (elapsed > timeout_sec) {
            // Закрываем соединение при любом таймауте ответа, чтобы запоздавший пакет
            // не был ошибочно принят за ответ на последующий запрос.
            handle_error("Таймаут ожидания ответа от сервера (" +
                             std::to_string(timeout_sec) +
                             " с), соединение закрыто во избежание рассинхронизации",
                         true);
        }
    }

    std::string host_;
    uint16_t port_;
    std::string nick_;
    bool debug_fsm_ = false;
    UniqueFd sock_;

    ClientState state_ = ClientState::CREATE_REQUEST;
    PendingOp pending_op_ = PendingOp::NONE;
    bool authenticated_ = false;
    bool running_ = true;
    bool fatal_error_ = false;
    bool stdin_eof_ = false;
    bool processing_stdin_ = false;

    std::chrono::steady_clock::time_point state_entered_at_{};
    std::chrono::steady_clock::time_point ping_sent_at_{};
    std::string read_buf_;
    std::string write_buf_;
    std::string stdin_buf_;
};

} // namespace

int main(int argc, char* argv[]) {
    bool debug_fsm = false;
    std::vector<const char*> pos_args;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--debug-fsm") == 0) {
            debug_fsm = true;
        } else {
            pos_args.push_back(argv[i]);
        }
    }

    if (pos_args.size() != 3) {
        std::cerr << "Использование: " << argv[0] << " [--debug-fsm] <host> <port> <nickname>\n"
                  << "Пример: " << argv[0] << " 127.0.0.1 8080 alice\n";
        return 1;
    }

    uint16_t port = 0;
    if (!chat::parse_port(pos_args[1], port)) {
        std::cerr << "[ERROR] Некорректный порт: " << pos_args[1] << " (нужно 1..65535)\n";
        return 1;
    }

    std::string nick = pos_args[2];
    if (!chat::is_valid_nick(nick)) {
        std::cerr << "[ERROR] Некорректный никнейм (1..24 символа: латиница, цифры, '_' и '-')\n";
        return 1;
    }

    if (!setup_signals()) {
        return 1;
    }

    ChatClient client(pos_args[0], port, nick, debug_fsm);
    if (!client.connect_to_server()) {
        return 1;
    }

    return client.run();
}

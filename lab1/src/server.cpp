#include "protocol.hpp"
#include "unique_fd.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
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
        std::cerr << "[FATAL] sigaction(SIGINT/SIGTERM): " << chat::errno_string(errno) << "\n";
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

// Состояния П2 (сервер) по диаграмме:
// 1. ожид. запрос -> 2.1. обработка запроса -> 3. отправка ответа -> 1. ожид. запрос
// 1. ожид. запрос -> 2.2. ошибка -> 1. ожид. запрос
enum class ServerState {
    WAIT_REQUEST,    // 1. ожид. запрос
    PROCESS_REQUEST, // 2.1. обработка запроса
    HANDLE_ERROR,    // 2.2. ошибка
    SEND_RESPONSE    // 3. отправка ответа
};

const char* state_name(ServerState st) {
    switch (st) {
        case ServerState::WAIT_REQUEST:    return "1. WAIT_REQUEST (ожид. запрос)";
        case ServerState::PROCESS_REQUEST: return "2.1. PROCESS_REQUEST (обработка запроса)";
        case ServerState::HANDLE_ERROR:    return "2.2. HANDLE_ERROR (ошибка)";
        case ServerState::SEND_RESPONSE:   return "3. SEND_RESPONSE (отправка ответа)";
    }
    return "UNKNOWN";
}

bool is_valid_transition(ServerState from, ServerState to) {
    if (from == to) {
        return true;
    }
    switch (from) {
        case ServerState::WAIT_REQUEST:
            return to == ServerState::PROCESS_REQUEST || to == ServerState::HANDLE_ERROR;
        case ServerState::PROCESS_REQUEST:
            return to == ServerState::SEND_RESPONSE || to == ServerState::HANDLE_ERROR;
        case ServerState::SEND_RESPONSE:
            return to == ServerState::WAIT_REQUEST || to == ServerState::HANDLE_ERROR;
        case ServerState::HANDLE_ERROR:
            return to == ServerState::WAIT_REQUEST;
    }
    return false;
}

struct ClientSession {
    UniqueFd fd;
    ServerState state = ServerState::WAIT_REQUEST;
    std::string peer_addr;
    std::string nickname;
    bool authenticated = false;
    bool closing_after_send = false;
    bool peer_eof = false;
    bool disconnect = false;
    std::string read_buf;
    std::string write_buf;
    std::deque<std::string> pending_history;
    std::time_t connected_at = 0;

    void transition(ServerState next, bool debug_fsm) {
        if (!is_valid_transition(state, next)) {
            std::cerr << "[FSM ERROR П2] Недопустимый переход " << state_name(state)
                      << " -> " << state_name(next) << " (" << peer_addr << ")\n";
            state = ServerState::HANDLE_ERROR;
            disconnect = true;
            return;
        }
        if (debug_fsm && state != next) {
            std::cout << "[FSM П2 " << peer_addr << "] " << state_name(state)
                      << " -> " << state_name(next) << "\n";
        }
        state = next;
    }

    bool enqueue(const std::string& line) {
        if (write_buf.size() + line.size() + 1 > chat::kMaxBufferSize * 4) {
            std::cerr << "[WARN] Переполнение буфера отправки у " << peer_addr << "\n";
            disconnect = true;
            return false;
        }
        write_buf.append(line);
        write_buf.push_back('\n');
        return true;
    }

    bool has_pending_output() const noexcept {
        return !write_buf.empty() || !pending_history.empty();
    }
};

class HistoryStore {
public:
    explicit HistoryStore(std::string file_path) : file_path_(std::move(file_path)) {
        load();
    }

    bool add(const std::string& entry) {
        entries_.push_back(entry);
        while (entries_.size() > chat::kMaxHistorySize) {
            entries_.pop_front();
        }

        std::ofstream out(file_path_, std::ios::app);
        if (!out) {
            std::cerr << "[WARN] Не удалось открыть файл истории '" << file_path_
                      << "': " << chat::errno_string(errno) << "\n";
            return false;
        }

        out << entry << '\n';
        out.flush();
        if (!out) {
            std::cerr << "[WARN] Ошибка записи в файл истории '" << file_path_
                      << "': " << chat::errno_string(errno) << "\n";
            return false;
        }

        out.close();
        if (out.fail()) {
            std::cerr << "[WARN] Ошибка закрытия файла истории '" << file_path_
                      << "': " << chat::errno_string(errno) << "\n";
            return false;
        }
        return true;
    }

    std::vector<std::string> last(std::size_t limit) const {
        if (limit == 0 || limit > entries_.size()) {
            limit = entries_.size();
        }
        std::vector<std::string> result;
        result.reserve(limit);
        auto start_it = entries_.end() - static_cast<std::ptrdiff_t>(limit);
        result.assign(start_it, entries_.end());
        return result;
    }

private:
    void load() {
        if (::access(file_path_.c_str(), F_OK) != 0) {
            if (errno != ENOENT) {
                std::cerr << "[WARN] Недоступен файл истории '" << file_path_
                          << "': " << chat::errno_string(errno) << "\n";
            }
            return;
        }

        std::ifstream in(file_path_);
        if (!in) {
            std::cerr << "[WARN] Не удалось открыть историю '" << file_path_
                      << "' для чтения: " << chat::errno_string(errno) << "\n";
            return;
        }

        std::string line;
        while (std::getline(in, line)) {
            std::string clean = chat::sanitize_text(line);
            if (!clean.empty()) {
                entries_.push_back(clean);
                while (entries_.size() > chat::kMaxHistorySize) {
                    entries_.pop_front();
                }
            }
        }
        if (in.bad()) {
            std::cerr << "[WARN] Ошибка ввода-вывода при чтении истории '" << file_path_
                      << "': " << chat::errno_string(errno) << "\n";
        }
    }

    std::string file_path_;
    std::deque<std::string> entries_;
};

class ChatServer {
public:
    ChatServer(uint16_t port, std::string history_file, bool debug_fsm)
        : port_(port), history_(std::move(history_file)), debug_fsm_(debug_fsm) {}

    bool start() {
        int raw_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (raw_fd < 0) {
            std::cerr << "[ERROR] socket(): " << chat::errno_string(errno) << "\n";
            return false;
        }
        listen_fd_.reset(raw_fd);

        int opt = 1;
        if (::setsockopt(listen_fd_.get(), SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
            std::cerr << "[ERROR] setsockopt(SO_REUSEADDR): " << chat::errno_string(errno) << "\n";
            return false;
        }

        if (!chat::set_nonblocking(listen_fd_.get())) {
            std::cerr << "[ERROR] fcntl(O_NONBLOCK): " << chat::errno_string(errno) << "\n";
            return false;
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(port_);

        if (::bind(listen_fd_.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            std::cerr << "[ERROR] bind(port " << port_ << "): " << chat::errno_string(errno) << "\n";
            return false;
        }

        if (::listen(listen_fd_.get(), SOMAXCONN) < 0) {
            std::cerr << "[ERROR] listen(): " << chat::errno_string(errno) << "\n";
            return false;
        }

        std::cout << "[INFO] TCP-сервер (П2) запущен на порту " << port_
                  << " (Ctrl+C для остановки)\n" << std::flush;
        return true;
    }

    void run() {
        while (!g_stop) {
            std::vector<pollfd> pfds;
            pfds.reserve(1 + clients_.size());

            pollfd lfd{};
            lfd.fd = listen_fd_.get();
            lfd.events = POLLIN;
            pfds.push_back(lfd);

            for (const auto& c : clients_) {
                pollfd p{};
                p.fd = c.fd.get();
                p.events = 0;
                if (!c.closing_after_send && !c.peer_eof) {
                    p.events |= POLLIN;
                }
                if (c.has_pending_output()) {
                    p.events |= POLLOUT;
                }
                pfds.push_back(p);
            }

            int ready = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 1000);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                std::cerr << "[ERROR] poll(): " << chat::errno_string(errno) << "\n";
                break;
            }

            if (ready > 0) {
                const std::size_t current_count = clients_.size();
                for (std::size_t i = 0; i < current_count; ++i) {
                    short revents = pfds[i + 1].revents;
                    if (revents != 0) {
                        handle_client_events(clients_[i], revents);
                    }
                }

                if (pfds[0].revents & POLLIN) {
                    accept_new_clients();
                }
            }

            check_handshake_timeouts();
            cleanup_disconnected_clients();
        }

        std::cout << "\n[INFO] Завершение работы сервера...\n" << std::flush;
        broadcast_system("Сервер завершает работу.");
        flush_best_effort();
        clients_.clear();
        listen_fd_.reset();
    }

private:
    void accept_new_clients() {
        while (true) {
            sockaddr_in cli_addr{};
            socklen_t cli_len = sizeof(cli_addr);
            int cfd = ::accept(listen_fd_.get(), reinterpret_cast<sockaddr*>(&cli_addr), &cli_len);
            if (cfd < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                if (errno == EINTR) {
                    continue;
                }
                std::cerr << "[ERROR] accept(): " << chat::errno_string(errno) << "\n";
                break;
            }

            UniqueFd client_fd(cfd);
            if (!chat::set_nonblocking(client_fd.get())) {
                std::cerr << "[WARN] Не удалось перевести клиентский сокет в O_NONBLOCK\n";
                continue;
            }

            char ip_buf[INET_ADDRSTRLEN]{};
            ::inet_ntop(AF_INET, &cli_addr.sin_addr, ip_buf, sizeof(ip_buf));

            ClientSession session;
            session.fd = std::move(client_fd);
            session.peer_addr = std::string(ip_buf) + ":" + std::to_string(ntohs(cli_addr.sin_port));
            session.connected_at = std::time(nullptr);
            session.state = ServerState::WAIT_REQUEST;

            std::cout << "[INFO] Подключение от " << session.peer_addr
                      << " [" << state_name(session.state) << "]\n";
            clients_.push_back(std::move(session));
        }
    }

    void handle_client_events(ClientSession& client, short revents) {
        if (revents & (POLLERR | POLLNVAL)) {
            client.transition(ServerState::HANDLE_ERROR, debug_fsm_);
            std::cerr << "[WARN] Ошибка сокета у " << client.peer_addr << "\n";
            client.disconnect = true;
            return;
        }

        if (revents & POLLIN) {
            read_from_client(client);
        }

        if (!client.disconnect && (revents & POLLOUT)) {
            write_to_client(client);
            if (!client.disconnect && client.state == ServerState::WAIT_REQUEST) {
                process_pending_lines(client);
            }
        }

        if (!client.disconnect && (revents & POLLHUP) && !(revents & POLLIN)) {
            client.peer_eof = true;
            process_pending_lines(client);
        }
    }

    void read_from_client(ClientSession& client) {
        char buf[2048];
        while (!client.disconnect && !client.closing_after_send) {
            ssize_t n = ::recv(client.fd.get(), buf, sizeof(buf), 0);
            if (n > 0) {
                client.read_buf.append(buf, static_cast<std::size_t>(n));
                process_pending_lines(client);
                if (client.disconnect || client.closing_after_send) {
                    return;
                }
                if (client.read_buf.size() > chat::kMaxBufferSize) {
                    enter_error(client, "buffer_overflow", true);
                    return;
                }
            } else if (n == 0) {
                client.peer_eof = true;
                break;
            } else {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                client.transition(ServerState::HANDLE_ERROR, debug_fsm_);
                std::cerr << "[WARN] recv(" << client.peer_addr << "): "
                          << chat::errno_string(errno) << "\n";
                client.disconnect = true;
                return;
            }
        }

        process_pending_lines(client);
    }

    void process_pending_lines(ClientSession& client) {
        while (!client.disconnect && !client.closing_after_send &&
               client.state == ServerState::WAIT_REQUEST) {
            std::size_t nl = client.read_buf.find('\n');
            if (nl == std::string::npos) {
                break;
            }
            std::string raw_line = client.read_buf.substr(0, nl);
            client.read_buf.erase(0, nl + 1);

            if (raw_line.size() > chat::kMaxLineLength) {
                enter_error(client, "line_too_long", false);
                continue;
            }
            process_command(client, chat::trim(raw_line));
        }

        if (!client.disconnect && client.peer_eof &&
            client.read_buf.find('\n') == std::string::npos &&
            !client.has_pending_output()) {
            client.disconnect = true;
        }
    }

    void pump_pending_history(ClientSession& client) {
        // Подкачиваем историю в write_buf порциями до kMaxBufferSize (16 КиБ),
        // оставляя запас в write_buf под системные/чатовые уведомления.
        while (!client.pending_history.empty() &&
               client.write_buf.size() < chat::kMaxBufferSize) {
            client.write_buf.append(client.pending_history.front());
            client.write_buf.push_back('\n');
            client.pending_history.pop_front();
        }
    }

    void write_to_client(ClientSession& client) {
        while (true) {
            pump_pending_history(client);
            if (client.write_buf.empty()) {
                break;
            }
            ssize_t n = ::send(client.fd.get(), client.write_buf.data(), client.write_buf.size(), 0);
            if (n > 0) {
                client.write_buf.erase(0, static_cast<std::size_t>(n));
            } else if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                client.transition(ServerState::HANDLE_ERROR, debug_fsm_);
                std::cerr << "[WARN] send(" << client.peer_addr << "): "
                          << chat::errno_string(errno) << "\n";
                client.disconnect = true;
                return;
            }
        }

        if (!client.has_pending_output()) {
            if (client.closing_after_send) {
                client.disconnect = true;
            } else if (client.state == ServerState::SEND_RESPONSE) {
                client.transition(ServerState::WAIT_REQUEST, debug_fsm_);
            }
        }
    }

    void enter_error(ClientSession& client, const std::string& reason, bool close_after) {
        client.transition(ServerState::HANDLE_ERROR, debug_fsm_);
        std::cerr << "[WARN] Ошибка у " << client.peer_addr << ": " << reason << "\n";
        if (!client.enqueue("ERR " + reason)) {
            return;
        }
        if (close_after) {
            client.closing_after_send = true;
            write_to_client(client);
        } else {
            client.transition(ServerState::WAIT_REQUEST, debug_fsm_);
            write_to_client(client);
        }
    }

    bool is_nick_taken(const std::string& nick) const {
        for (const auto& c : clients_) {
            if (c.authenticated && !c.disconnect && c.nickname == nick) {
                return true;
            }
        }
        return false;
    }

    void process_command(ClientSession& client, const std::string& line) {
        if (line.empty()) {
            return;
        }

        std::string cmd;
        std::string arg;
        std::size_t sp = line.find(' ');
        if (sp == std::string::npos) {
            cmd = line;
        } else {
            cmd = line.substr(0, sp);
            arg = chat::trim(line.substr(sp + 1));
        }

        // Базовый ping/pong доступен сразу после подключения
        if (cmd == "PING") {
            client.transition(ServerState::PROCESS_REQUEST, debug_fsm_);
            if (!client.enqueue("PONG")) {
                return;
            }
            client.transition(ServerState::SEND_RESPONSE, debug_fsm_);
            write_to_client(client);
            return;
        }

        if (cmd == "QUIT") {
            client.transition(ServerState::PROCESS_REQUEST, debug_fsm_);
            if (!client.enqueue("BYE")) {
                return;
            }
            client.closing_after_send = true;
            client.transition(ServerState::SEND_RESPONSE, debug_fsm_);
            write_to_client(client);
            return;
        }

        if (cmd == "HELLO") {
            if (client.authenticated) {
                enter_error(client, "already_authenticated", false);
                return;
            }
            if (!chat::is_valid_nick(arg)) {
                enter_error(client, "invalid_nickname", false);
                return;
            }
            if (is_nick_taken(arg)) {
                enter_error(client, "nickname_in_use", false);
                return;
            }

            client.transition(ServerState::PROCESS_REQUEST, debug_fsm_);
            client.nickname = arg;
            client.authenticated = true;
            if (!client.enqueue("WELCOME " + client.nickname)) {
                return;
            }
            client.transition(ServerState::SEND_RESPONSE, debug_fsm_);
            write_to_client(client);

            std::cout << "[INFO] " << client.peer_addr << " вошёл как '" << client.nickname << "'\n";
            broadcast_system(client.nickname + " присоединился к чату.");
            return;
        }

        if (cmd == "MSG") {
            if (!client.authenticated) {
                enter_error(client, "handshake_required", false);
                return;
            }
            std::string clean = chat::sanitize_text(arg);
            if (clean.empty()) {
                enter_error(client, "empty_message", false);
                return;
            }

            client.transition(ServerState::PROCESS_REQUEST, debug_fsm_);
            std::string formatted = chat::current_timestamp() + " " + client.nickname + ": " + clean;
            bool saved = history_.add(formatted);
            broadcast_chat(formatted);

            // Если запись в файл истории не удалась, явно уведомляем отправителя:
            // сообщение доставлено активным участникам, но не сохранено на диск.
            if (!client.enqueue(saved ? "OK" : "OK_WARN history_save_failed")) {
                return;
            }
            client.transition(ServerState::SEND_RESPONSE, debug_fsm_);
            write_to_client(client);
            return;
        }

        if (cmd == "HISTORY") {
            if (!client.authenticated) {
                enter_error(client, "handshake_required", false);
                return;
            }
            std::size_t limit = chat::kMaxHistorySize;
            if (!arg.empty()) {
                if (!chat::parse_positive_size(arg, limit)) {
                    enter_error(client, "invalid_history_limit", false);
                    return;
                }
                if (limit > chat::kMaxHistorySize) {
                    limit = chat::kMaxHistorySize;
                }
            }

            client.transition(ServerState::PROCESS_REQUEST, debug_fsm_);
            auto items = history_.last(limit);
            client.pending_history.push_back("HISTORY_BEGIN " + std::to_string(items.size()));
            for (const auto& item : items) {
                client.pending_history.push_back("HISTORY_ITEM " + item);
            }
            client.pending_history.push_back("HISTORY_END");
            client.transition(ServerState::SEND_RESPONSE, debug_fsm_);
            write_to_client(client);
            return;
        }

        enter_error(client, "unknown_command", false);
    }

    void broadcast_chat(const std::string& formatted) {
        std::cout << formatted << "\n";
        for (auto& c : clients_) {
            if (c.authenticated && !c.disconnect && !c.closing_after_send) {
                c.enqueue("CHAT " + formatted);
            }
        }
    }

    void broadcast_system(const std::string& text) {
        std::cout << "[SYS] " << text << "\n";
        for (auto& c : clients_) {
            if (c.authenticated && !c.disconnect && !c.closing_after_send) {
                c.enqueue("SYS " + text);
            }
        }
    }

    void check_handshake_timeouts() {
        constexpr std::time_t kHandshakeTimeoutSec = 30;
        std::time_t now = std::time(nullptr);
        for (auto& c : clients_) {
            if (!c.authenticated && !c.closing_after_send && !c.disconnect &&
                (now - c.connected_at) > kHandshakeTimeoutSec) {
                enter_error(c, "handshake_timeout", true);
            }
        }
    }

    void cleanup_disconnected_clients() {
        std::vector<std::string> left_nicks;
        clients_.erase(
            std::remove_if(clients_.begin(), clients_.end(), [&](const ClientSession& c) {
                if (c.disconnect) {
                    std::cout << "[INFO] Отключён " << c.peer_addr
                              << (c.nickname.empty() ? "" : " (" + c.nickname + ")") << "\n";
                    if (c.authenticated && !c.nickname.empty()) {
                        left_nicks.push_back(c.nickname);
                    }
                    return true;
                }
                return false;
            }),
            clients_.end()
        );

        for (const auto& nick : left_nicks) {
            broadcast_system(nick + " покинул чат.");
        }
    }

    void flush_best_effort() {
        for (auto& c : clients_) {
            if (!c.write_buf.empty() && c.fd.valid()) {
                ::send(c.fd.get(), c.write_buf.data(), c.write_buf.size(), 0);
            }
        }
    }

    uint16_t port_;
    UniqueFd listen_fd_;
    std::vector<ClientSession> clients_;
    HistoryStore history_;
    bool debug_fsm_ = false;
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

    if (pos_args.size() > 2) {
        std::cerr << "Использование: " << argv[0] << " [--debug-fsm] [port] [history_file]\n";
        return 1;
    }

    uint16_t port = chat::kDefaultPort;
    std::string history_file = "chat_history.log";

    if (pos_args.size() >= 1) {
        if (!chat::parse_port(pos_args[0], port)) {
            std::cerr << "Ошибка: некорректный порт '" << pos_args[0] << "' (нужно 1..65535)\n";
            return 1;
        }
    }
    if (pos_args.size() >= 2) {
        history_file = pos_args[1];
    }

    if (!setup_signals()) {
        return 1;
    }

    ChatServer server(port, history_file, debug_fsm);
    if (!server.start()) {
        return 1;
    }

    server.run();
    return 0;
}

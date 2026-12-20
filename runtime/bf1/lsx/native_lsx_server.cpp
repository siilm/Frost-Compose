#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "bf1/lsx/native_lsx_server.hpp"
#include "bf1/lsx/lsx_crypto.hpp"
#include "core/log.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

namespace fc::bf1::lsx {

namespace {

constexpr size_t kMaxLsxFrameBytes = 256u * 1024u;

int64_t now_qpc() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

std::string xml_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8u);
    for (char c : s) {
        switch (c) {
            case '&':  out += "&amp;"; break;
            case '<':  out += "&lt;"; break;
            case '>':  out += "&gt;"; break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:   out.push_back(c); break;
        }
    }
    return out;
}

std::string extract_xml_attr(const std::string& xml, const char* attr_name) {
    const std::string needle = std::string(attr_name) + "=";
    size_t pos = 0;
    while ((pos = xml.find(needle, pos)) != std::string::npos) {
        // Ensure attribute boundary (preceded by whitespace or '<')
        if (pos > 0) {
            const char prev = xml[pos - 1u];
            if (!std::isspace(static_cast<unsigned char>(prev)) && prev != '<') {
                pos += needle.size();
                continue;
            }
        }
        size_t val_start = pos + needle.size();
        if (val_start >= xml.size()) return {};
        const char quote = xml[val_start];
        if (quote != '"' && quote != '\'') {
            pos += needle.size();
            continue;
        }
        ++val_start;
        const size_t val_end = xml.find(quote, val_start);
        if (val_end == std::string::npos) return {};
        return xml.substr(val_start, val_end - val_start);
    }
    return {};
}

std::string trim_copy(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1u]))) --e;
    return s.substr(b, e - b);
}

std::string format_iso_utc_now() {
    std::time_t t = std::time(nullptr);
    std::tm tm_val{};
    localtime_s(&tm_val, &t);
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
                  tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
                  tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec);
    return std::string(buf);
}

bool send_nul_frame(SOCKET sock, const std::string& payload) {
    std::string wire = payload;
    wire.push_back('\0');
    size_t sent = 0;
    while (sent < wire.size()) {
        const int n = send(sock, wire.data() + sent, static_cast<int>(wire.size() - sent), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recv_nul_frame(SOCKET sock, std::string& carry_buf, std::string& out_frame) {
    while (true) {
        const size_t nul = carry_buf.find('\0');
        if (nul != std::string::npos) {
            out_frame = carry_buf.substr(0, nul);
            carry_buf.erase(0, nul + 1u);
            return true;
        }
        if (carry_buf.size() >= kMaxLsxFrameBytes) {
            return false;
        }
        char chunk[4096];
        const int n = recv(sock, chunk, sizeof(chunk), 0);
        if (n <= 0) return false;
        carry_buf.append(chunk, static_cast<size_t>(n));
    }
}

std::string make_get_config_response(const std::string& id, const std::string& sender) {
    return
        "<LSX><Response id=\"" + id + "\" sender=\"" + sender + "\">"
        "<GetConfigResponse>"
        "<Service Facility=\"SDK\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"PROFILE\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"PRESENCE\" Name=\"XMPP\" />"
        "<Service Facility=\"FRIENDS\" Name=\"XMPP\" />"
        "<Service Facility=\"COMMERCE\" Name=\"Commerce\" />"
        "<Service Facility=\"RECENTPLAYER\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"IGO\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"MISC\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"LOGIN\" Name=\"EALS\" />"
        "<Service Facility=\"UTILITY\" Name=\"Utility\" />"
        "<Service Facility=\"XMPP\" Name=\"XMPP\" />"
        "<Service Facility=\"CHAT\" Name=\"XMPP\" />"
        "<Service Facility=\"IGO_EVENT\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"EALS_EVENTS\" Name=\"EALS\" />"
        "<Service Facility=\"LOGIN_EVENT\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"INVITE_EVENT\" Name=\"XMPP\" />"
        "<Service Facility=\"PROFILE_EVENT\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"PRESENCE_EVENT\" Name=\"XMPP\" />"
        "<Service Facility=\"FRIENDS_EVENT\" Name=\"XMPP\" />"
        "<Service Facility=\"COMMERCE_EVENT\" Name=\"Commerce\" />"
        "<Service Facility=\"CHAT_EVENT\" Name=\"XMPP\" />"
        "<Service Facility=\"DOWNLOAD_EVENT\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"PERMISSION\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"RESOURCES\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"BLOCKED_USERS\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"BLOCKED_USER_EVENT\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"GET_USERID\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"ONLINE_STATUS_EVENT\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"ACHIEVEMENT\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"ACHIEVEMENT_EVENT\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"BROADCAST_EVENT\" Name=\"EbisuSDK\" />"
        "<Service Facility=\"PROGRESSIVE_INSTALLATION\" Name=\"PI\" />"
        "<Service Facility=\"PROGRESSIVE_INSTALLATION_EVENT\" Name=\"PI\" />"
        "<Service Facility=\"CONTENT\" Name=\"EbisuSDK\" />"
        "</GetConfigResponse>"
        "</Response></LSX>";
}

std::string extract_xml_element_text(const std::string& xml, const char* tag_name) {
    const std::string open = std::string("<") + tag_name + ">";
    const std::string close = std::string("</") + tag_name + ">";
    const size_t s = xml.find(open);
    if (s == std::string::npos) return {};
    const size_t e = xml.find(close, s + open.size());
    if (e == std::string::npos || e <= s + open.size()) return {};
    return trim_copy(xml.substr(s + open.size(), e - (s + open.size())));
}

} // namespace

NativeLsxServer::~NativeLsxServer() {
    stop();
}

bool NativeLsxServer::start(const NativeLsxConfig& cfg, std::string& out_error) {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    cfg_ = cfg;
    if (cfg_.player_name.empty()) cfg_.player_name = "FC_Player";
    if (cfg_.language.empty()) cfg_.language = "zh_CN";
    if (cfg_.content_id.empty()) cfg_.content_id = "1026023";
    if (cfg_.persona_id == 0) {
        const uint64_t pid = static_cast<uint64_t>(GetCurrentProcessId());
        cfg_.persona_id = 1201610000ULL + (pid % 890000ULL);
    }
    if (cfg_.user_id == 0) {
        const uint64_t pid = static_cast<uint64_t>(GetCurrentProcessId());
        cfg_.user_id = 1001006900000ULL + (pid % 90000ULL);
    }

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        out_error = "WSAStartup failed";
        return false;
    }
    wsa_started_ = true;

    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        out_error = "socket() failed: wsa=" + std::to_string(WSAGetLastError());
        WSACleanup();
        wsa_started_ = false;
        return false;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; // OS assigns an exclusive free ephemeral port on 127.0.0.1

    if (bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(sock, SOMAXCONN) != 0) {
        out_error = "bind/listen(127.0.0.1:0) failed: wsa=" + std::to_string(WSAGetLastError());
        closesocket(sock);
        WSACleanup();
        wsa_started_ = false;
        return false;
    }

    sockaddr_in bound{};
    int bound_len = sizeof(bound);
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &bound_len) != 0 || bound.sin_port == 0) {
        out_error = "getsockname() failed: wsa=" + std::to_string(WSAGetLastError());
        closesocket(sock);
        WSACleanup();
        wsa_started_ = false;
        return false;
    }

    listen_sock_ = static_cast<uintptr_t>(sock);
    listen_port_.store(ntohs(bound.sin_port), std::memory_order_release);
    stop_requested_.store(false, std::memory_order_release);
    connections_accepted_.store(0, std::memory_order_release);
    requests_handled_.store(0, std::memory_order_release);
    first_accept_qpc_.store(0, std::memory_order_release);
    ready_qpc_.store(now_qpc(), std::memory_order_release);
    running_.store(true, std::memory_order_release);

    accept_thread_ = std::thread(&NativeLsxServer::accept_loop, this, listen_sock_);

    fc::log::info("lsx", "NativeLsxServer listening", {
        {"port", std::to_string(listen_port_.load())},
        {"identity_configured", !cfg_.player_name.empty() && cfg_.persona_id && cfg_.user_id ? "true" : "false"}
    });
    return true;
}

void NativeLsxServer::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel) && !accept_thread_.joinable()) {
        return;
    }
    stop_requested_.store(true, std::memory_order_release);

    if (listen_sock_ != static_cast<uintptr_t>(~0ULL)) {
        closesocket(static_cast<SOCKET>(listen_sock_));
        listen_sock_ = static_cast<uintptr_t>(~0ULL);
    }

    if (accept_thread_.joinable()) accept_thread_.join();
    {
        std::lock_guard lock(clients_mtx_);
        for (const auto& client : clients_) {
            if (client.socket != INVALID_SOCKET) shutdown(client.socket, SD_BOTH);
        }
    }
    for (auto& client : clients_) if (client.thread.joinable()) client.thread.join();
    clients_.clear();

    listen_port_.store(0, std::memory_order_release);
    if (wsa_started_) {
        WSACleanup();
        wsa_started_ = false;
    }
}

NativeLsxStats NativeLsxServer::stats() const {
    NativeLsxStats st{};
    st.running = running_.load(std::memory_order_acquire);
    st.listen_port = listen_port_.load(std::memory_order_acquire);
    st.connections_accepted = connections_accepted_.load(std::memory_order_acquire);
    st.requests_handled = requests_handled_.load(std::memory_order_acquire);
    st.ready_qpc = ready_qpc_.load(std::memory_order_acquire);
    st.first_accept_qpc = first_accept_qpc_.load(std::memory_order_acquire);
    st.persona_id = cfg_.persona_id;
    st.user_id = cfg_.user_id;
    st.player_name = cfg_.player_name;
    return st;
}

void NativeLsxServer::reap_finished_clients() {
    std::lock_guard lock(clients_mtx_);
    for (auto it = clients_.begin(); it != clients_.end();) {
        if (it->socket != INVALID_SOCKET) { ++it; continue; }
        // A worker publishes INVALID_SOCKET after its final access to the server.
        it->thread.join();
        it = clients_.erase(it);
    }
}

void NativeLsxServer::accept_loop(uintptr_t listener) {
    const SOCKET lsock = static_cast<SOCKET>(listener);
    while (!stop_requested_.load(std::memory_order_acquire)) {
        sockaddr_in peer{};
        int peer_len = sizeof(peer);
        SOCKET client = accept(lsock, reinterpret_cast<sockaddr*>(&peer), &peer_len);
        if (client == INVALID_SOCKET) {
            if (stop_requested_.load(std::memory_order_acquire)) break;
            Sleep(5);
            continue;
        }
        int64_t expected = 0;
        first_accept_qpc_.compare_exchange_strong(expected, now_qpc(), std::memory_order_acq_rel);
        connections_accepted_.fetch_add(1u, std::memory_order_relaxed);

        const uintptr_t raw = static_cast<uintptr_t>(client);
        fc::log::info("lsx", "accepted LSX client socket");
        reap_finished_clients();
        std::lock_guard lock(clients_mtx_);
        if (stop_requested_.load() || clients_.size() >= 32) {
            closesocket(client);
            continue;
        }
        try {
            clients_.push_back({raw, {}});
            clients_.back().thread = std::thread([this, raw] {
                try { handle_client(raw); }
                catch (...) { fc::log::error("lsx", "LSX client handler failed"); }
                std::lock_guard guard(clients_mtx_);
                for (auto& entry : clients_) {
                    if (entry.socket == raw) { entry.socket = INVALID_SOCKET; break; }
                }
                closesocket(raw);
            });
        } catch (...) {
            if (!clients_.empty() && clients_.back().socket == raw) clients_.pop_back();
            closesocket(raw);
        }
    }
}

void NativeLsxServer::handle_client(uintptr_t client_sock_raw) {
    SOCKET sock = static_cast<SOCKET>(client_sock_raw);
    const std::string server_challenge_key = generate_random_hex_key();
    const std::string challenge_xml =
        "<LSX>\r\n"
        "    <Event sender=\"EALS\">\r\n"
        "        <Challenge build=\"release\" key=\"" + server_challenge_key + "\" version=\"10,5,30,15625\" />\r\n"
        "    </Event>\r\n"
        "</LSX>";

    if (!send_nul_frame(sock, challenge_xml)) {
        return;
    }

    std::string carry;
    std::string frame;
    bool encrypted = false;
    std::array<uint8_t, 16> session_key{};

    while (!stop_requested_.load(std::memory_order_acquire)) {
        if (!recv_nul_frame(sock, carry, frame)) {
            break;
        }
        if (frame.empty()) continue;

        if (!encrypted) {
            if (frame.find("<ChallengeResponse") == std::string::npos) {
                fc::log::warn("lsx", "unexpected plaintext frame before ChallengeResponse");
                break;
            }
            const std::string req_id = extract_xml_attr(frame, "id");
            const std::string client_key = extract_xml_attr(frame, "key");
            const std::string peer_cid = extract_xml_element_text(frame, "ContentId");
            if (!peer_cid.empty()) {
                std::lock_guard<std::mutex> cid_lk(cfg_mtx_);
                cfg_.content_id = peer_cid;
            }
            if (client_key.empty()) {
                fc::log::warn("lsx", "ChallengeResponse missing client key");
                break;
            }
            std::string accepted_hex;
            if (!encrypt_lsx_hex(kHandshakeKey, client_key, accepted_hex) ||
                !derive_session_key_from_accepted_response(accepted_hex, session_key)) {
                fc::log::error("lsx", "failed to derive LSX session key");
                break;
            }
            const std::string accepted_xml =
                "<LSX>\r\n"
                "    <Response id=\"" + (req_id.empty() ? "1" : req_id) + "\" sender=\"EALS\">\r\n"
                "        <ChallengeAccepted response=\"" + accepted_hex + "\" />\r\n"
                "    </Response>\r\n"
                "</LSX>";
            if (!send_nul_frame(sock, accepted_xml)) break;
            encrypted = true;
            continue;
        }

        std::string request_xml;
        if (!decrypt_lsx_hex(session_key, frame, request_xml)) {
            fc::log::warn("lsx", "failed to decrypt LSX request frame", {
                {"len", std::to_string(frame.size())}
            });
            break;
        }

        requests_handled_.fetch_add(1u, std::memory_order_relaxed);
        const std::string response_xml = build_response_xml(request_xml);
        if (response_xml.empty()) continue;

        std::string resp_hex;
        if (!encrypt_lsx_hex(session_key, response_xml, resp_hex)) {
            fc::log::error("lsx", "failed to encrypt LSX response frame");
            break;
        }
        if (!send_nul_frame(sock, resp_hex)) {
            break;
        }
    }

}

std::string NativeLsxServer::build_response_xml(const std::string& request_xml) {
    const std::string id = extract_xml_attr(request_xml, "id");
    const std::string recipient = extract_xml_attr(request_xml, "recipient");
    const std::string rid = id.empty() ? "0" : xml_escape(id);
    const std::string sender = recipient.empty() ? "EbisuSDK" : xml_escape(recipient);

    // Dispatch only the direct operation, not a prefix or a nested tag. Never log peer-supplied names.
    const auto request = request_xml.find("<Request");
    const auto end = request_xml.find('>', request);
    const auto op = end == std::string::npos ? end : request_xml.find_first_not_of(" \t\r\n", end + 1);
    const auto find_handler = [&](const char* tag) {
        if (op == std::string::npos || request_xml.compare(op, std::strlen(tag), tag) != 0 ||
            request_xml.find_first_of(" \t\r\n/>", op) != op + std::strlen(tag)) return std::string::npos;
        fc::log::info("lsx", "LSX request received", {{"handler", tag + 1}});
        return op;
    };
    if (find_handler("<GetConfig") != std::string::npos) {
        return make_get_config_response(rid, sender);
    }

    if (find_handler("<GetProfile") != std::string::npos) {
        return
            "<LSX><Response id=\"" + rid + "\" sender=\"" + sender + "\">"
            "<GetProfileResponse PersonaId=\"" + std::to_string(cfg_.persona_id) +
            "\" Persona=\"" + xml_escape(cfg_.player_name) +
            "\" Country=\"US\" GeoCountry=\"US\" UserIndex=\"0\" IsTrialSubscriber=\"false\""
            " AvatarId=\"##AvatarId##\" IsUnderAge=\"false\" IsSubscriber=\"false\""
            " IsSteamSubscriber=\"false\" SubscriberLevel=\"2\" CommerceCurrency=\"USD\""
            " UserId=\"" + std::to_string(cfg_.user_id) + "\" CommerceCountry=\"US\" />"
            "</Response></LSX>";
    }

    if (find_handler("<GetSetting") != std::string::npos) {
        const std::string sid = extract_xml_attr(request_xml, "SettingId");
        std::string val = "false";
        if (sid == "ENVIRONMENT") {
            val = "production";
        } else if (sid == "IS_IGO_ENABLED" || sid == "IS_IGO_AVAILABLE") {
            val = "false";
        } else if (sid == "IS_IN_OFFLINE_MODE") {
            val = "true";
        }
        return
            "<LSX><Response id=\"" + rid + "\" sender=\"" + sender + "\">"
            "<GetSettingResponse Setting=\"" + xml_escape(val) + "\" />"
            "</Response></LSX>";
    }

    if (find_handler("<GetGameInfo") != std::string::npos) {
        const std::string gid = extract_xml_attr(request_xml, "GameInfoId");
        std::string val;
        if (gid == "FREETRIAL") {
            val = "false";
        } else if (gid == "LANGUAGES") {
            val = "ar_SA,en_US,ko_KR,zh_CN,zh_TW,de_DE,es_ES,es_MX,fr_FR,it_IT,ja_JP,pl_PL,pt_BR,ru_RU";
        } else if (gid == "DISPLAY_NAME") {
            val = "Battlefield 1";
        } else if (gid == "INSTALLED_LANGUAGE") {
            val = cfg_.language;
        } else if (gid == "MAX_GROUP_SIZE") {
            val = "16";
        } else if (gid == "FULL_GAME_PURCHASED" || gid == "FULL_GAME_RELEASED" || gid == "UP_TO_DATE") {
            val = "true";
        } else {
            val = "false";
        }
        return
            "<LSX><Response id=\"" + rid + "\" sender=\"" + sender + "\">"
            "<GetGameInfoResponse GameInfo=\"" + xml_escape(val) + "\" />"
            "</Response></LSX>";
    }

    if (find_handler("<GetAllGameInfo") != std::string::npos) {
        return
            "<LSX><Response id=\"" + rid + "\" sender=\"" + sender + "\">"
            "<GetAllGameInfoResponse InstalledVersion=\"1.0.0.0\""
            " Languages=\"en_US,zh_TW,de_DE,es_ES,es_MX,fr_FR,it_IT,ja_JP,pl_PL,pt_BR,ru_RU,zh_CN,zh_HK\""
            " SystemTime=\"" + format_iso_utc_now() + "\""
            " DisplayName=\"Battlefield 1\""
            " EntitlementSource=\"ORIGIN\" FullGameReleased=\"true\""
            " FullGameReleaseDate=\"2016-10-21T00:00:00\" Expiration=\"0000-00-00T00:00:00\""
            " MaxGroupSize=\"16\" FullGamePurchased=\"true\" AvailableVersion=\"1.0.0.0\" UpToDate=\"true\""
            " HasExpiration=\"false\" InstalledLanguage=\"" + xml_escape(cfg_.language) + "\" FreeTrial=\"false\" />"
            "</Response></LSX>";
    }

    if (find_handler("<IsProgressiveInstallationAvailable") != std::string::npos) {
        return
            "<LSX><Response id=\"" + rid + "\" sender=\"" + sender + "\">"
            "<IsProgressiveInstallationAvailableResponse Available=\"false\" ItemId=\"Origin.OFR.50.0001455\" />"
            "</Response></LSX>";
    }

    if (find_handler("<GetInternetConnectedState") != std::string::npos) {
        return
            "<LSX><Response id=\"" + rid + "\" sender=\"" + sender + "\">"
            "<InternetConnectedState connected=\"1\" />"
            "</Response></LSX>";
    }

    if (find_handler("<GetAuthCode") != std::string::npos) {
        return
            "<LSX><Response id=\"" + rid + "\" sender=\"" + sender + "\">"
            "<GetAuthCodeResponse AuthCode=\"FC_OFFLINE_LOCAL_AUTH\" />"
            "</Response></LSX>";
    }

    if (find_handler("<QueryEntitlements") != std::string::npos) {
        return
            "<LSX><Response id=\"" + rid + "\" sender=\"" + sender + "\">"
            "<QueryEntitlementsResponse />"
            "</Response></LSX>";
    }

    if (find_handler("<GetPresence") != std::string::npos) {
        return
            "<LSX><Response id=\"" + rid + "\" sender=\"" + sender + "\">"
            "<GetPresenceResponse UserId=\"" + std::to_string(cfg_.user_id) + "\" Presence=\"ONLINE\" />"
            "</Response></LSX>";
    }

    fc::log::warn("lsx", "Unsupported LSX request", {{"handler", "unknown"}});
    return
        "<LSX><Response id=\"" + rid + "\" sender=\"" + sender + "\">"
        "<ErrorSuccess Code=\"-1\" Description=\"Unsupported request\" />"
        "</Response></LSX>";
}

} // namespace fc::bf1::lsx

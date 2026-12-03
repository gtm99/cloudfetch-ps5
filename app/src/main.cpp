/*
 * CloudFetch home-screen app.
 * SPDX-License-Identifier: GPL-3.0-or-later  (it builds on ps5-native-app-boilerplate)
 *
 * Opening the tile:
 *   1. asks the CloudFetch payload on 127.0.0.1:9595 if it is running,
 *   2. if not, sends /app0/assets/cloudfetch.elf to the ELF loader on 127.0.0.1:9021 (once),
 *   3. waits for it, then asks it to open its page in the PS5 web browser.
 * The payload keeps running after this app is closed; downloads never depend on the app.
 */

#include "demo_renderer.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <array>
#include <span>

namespace
{
constexpr int app_port = 9595;  // CloudFetch's default port
constexpr int loader_port = 9021;
constexpr const char *elf_path = "/app0/assets/cloudfetch.elf";

enum class Step
{
    check,
    wait_start,
    open_browser,
    done,
    failed
};

Step step = Step::check;
bool elf_sent = false;
double step_started = 0;
double last_try = -10;
std::array<char, 96> line1{};
std::array<char, 96> line2{};
std::array<char, 96> line3{};
std::array<char, 48> version{};

double now_s() noexcept
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
}

void set_text(std::array<char, 96> &dst, const char *src) noexcept
{
    // The demo font only has capitals, digits and . : - % /
    std::size_t i = 0;
    for (; src[i] && i + 1 < dst.size(); i++)
    {
        char c = src[i];
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
        dst[i] = c;
    }
    dst[i] = '\0';
}

int connect_local(int port, int timeout_s) noexcept
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    timeval tv{timeout_s, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    sockaddr_in a{};
    a.sin_len = sizeof a;
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<unsigned short>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<const sockaddr *>(&a), sizeof a) != 0)
    {
        (void)close(fd);
        return -1;
    }
    return fd;
}

bool send_all(int fd, const void *data, size_t len) noexcept
{
    const auto *p = static_cast<const char *>(data);
    while (len > 0)
    {
        const ssize_t n = send(fd, p, len, 0);
        if (n <= 0)
            return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

// Returns the HTTP status (0 when nothing answers) and copies the body.
int http(const char *method, const char *path, char *out, std::size_t cap) noexcept
{
    out[0] = '\0';
    const int fd = connect_local(app_port, 2);
    if (fd < 0)
        return 0;
    char head[256];
    const int hlen = snprintf(head, sizeof head,
                              "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                              "Content-Length: 2\r\nConnection: close\r\n\r\n{}",
                              method, path);
    char reply[2048];
    size_t len = 0;
    if (hlen > 0 && send_all(fd, head, static_cast<size_t>(hlen)))
    {
        while (len < sizeof reply - 1)
        {
            const ssize_t n = recv(fd, reply + len, sizeof reply - 1 - len, 0);
            if (n <= 0)
                break;
            len += static_cast<size_t>(n);
        }
    }
    (void)close(fd);
    reply[len] = '\0';
    if (len < 12 || strncmp(reply, "HTTP/1.", 7) != 0)
        return 0;
    const char *body = strstr(reply, "\r\n\r\n");
    if (body)
        snprintf(out, cap, "%s", body + 4);
    return atoi(reply + 9);
}

bool json_text(const char *json, const char *key, char *out, std::size_t cap) noexcept
{
    char pat[48];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p)
        return false;
    p += strlen(pat);
    std::size_t i = 0;
    while (p[i] && p[i] != '"' && i + 1 < cap)
    {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
    return true;
}

// 0 ok, -1 missing, -2 no loader, -3 not an ELF
int send_payload() noexcept
{
    static unsigned char elf[8 << 20];
    const int file = open(elf_path, O_RDONLY);
    if (file < 0)
        return -1;
    size_t len = 0;
    for (;;)
    {
        const ssize_t n = read(file, elf + len, sizeof elf - len);
        if (n <= 0)
            break;
        len += static_cast<size_t>(n);
        if (len == sizeof elf)
            break;
    }
    (void)close(file);
    if (len < 64 || len == sizeof elf || memcmp(elf, "\x7f" "ELF", 4) != 0)
        return -3;
    const int s = connect_local(loader_port, 5);
    if (s < 0)
        return -2;
    const bool ok = send_all(s, elf, len);
    (void)close(s);
    return ok ? 0 : -2;
}

// Is CloudFetch answering? Fills the address lines when it is.
bool running() noexcept
{
    char body[512];
    if (http("GET", "/api/ping", body, sizeof body) != 200 || !strstr(body, "\"cloudfetch\""))
        return false;
    char ip[64] = "", ver[32] = "", buf[96];
    json_text(body, "ip", ip, sizeof ip);
    json_text(body, "version", ver, sizeof ver);
    snprintf(buf, sizeof buf, "From a phone or PC: http://%s:%d", ip, app_port);
    set_text(line3, buf);
    snprintf(version.data(), version.size(), "CLOUDFETCH %s", ver);
    return true;
}

void advance() noexcept
{
    const double t = now_s();
    switch (step)
    {
    case Step::check:
        if (t - last_try < 1.0)
            return;
        last_try = t;
        if (running())
        {
            step = Step::open_browser;
            return;
        }
        if (elf_sent)
            return;
        set_text(line1, "Starting CloudFetch...");
        switch (send_payload())
        {
        case 0:
            elf_sent = true;
            step = Step::wait_start;
            step_started = t;
            break;
        case -1:
            set_text(line1, "cloudfetch.elf is missing from the app folder");
            step = Step::failed;
            break;
        case -2:
            set_text(line1, "No ELF loader on port 9021");
            set_text(line2, "Run your exploit chain first. Then open this again.");
            step = Step::failed;
            break;
        default:
            set_text(line1, "cloudfetch.elf in the app folder is damaged");
            step = Step::failed;
            break;
        }
        return;
    case Step::wait_start:
        if (t - last_try < 1.0)
            return;
        last_try = t;
        if (running())
        {
            step = Step::open_browser;
            return;
        }
        if (t - step_started > 20)
        {
            set_text(line1, "CloudFetch did not start");
            set_text(line2, "If its port is not 9595 open its page in the browser.");
            step = Step::failed;
        }
        return;
    case Step::open_browser:
    {
        char body[256];
        set_text(line1, "CloudFetch is running. Opening the browser...");
        const int st = http("POST", "/api/open-browser", body, sizeof body);
        if (st == 200)
        {
            set_text(line1, "CloudFetch is running in the background.");
            set_text(line2, "Downloads continue after you close this app.");
        }
        else
        {
            set_text(line1, "CloudFetch is running. The browser did not open.");
            set_text(line2, "Open the web browser and go to http://127.0.0.1:9595");
        }
        step = Step::done;
        return;
    }
    case Step::done:
    case Step::failed:
        return;
    }
}

void draw(ps5::demo::Canvas &canvas) noexcept
{
    using ps5::demo::Color;
    advance();
    canvas.clear(Color::background);
    canvas.text(120, 110, "CLOUDFETCH", 16, Color::white);
    canvas.rectangle(120, 260, 1680, 8, Color::cyan);
    canvas.rectangle(120, 340, 1680, 520, Color::panel);
    const Color c1 = step == Step::failed ? Color::yellow : Color::white;
    canvas.text(170, 400, line1.data(), 5, c1);
    canvas.text(170, 500, line2.data(), 4, Color::white);
    canvas.text(170, 640, line3.data(), 4, Color::cyan);
    canvas.text(170, 760, "PRESS THE PS BUTTON TO CLOSE THIS APP.", 3, Color::white);
    canvas.text(120, 960, version.data(), 3, Color::cyan);
}
} // namespace

int main()
{
    set_text(line1, "Looking for CloudFetch...");
    ps5::demo::run_frames(draw, "CLOUDFETCH");
}

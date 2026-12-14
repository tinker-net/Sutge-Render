#include "server.hpp"
#include "settings.hpp"

#include <curl/curl.h>
#include <csignal>
#include <fstream>
#include <memory>
#include <spawn.h>
#include <sys/wait.h>

extern char** environ;

namespace {

class Panel {
public:
    Panel(const char* executable, const std::filesystem::path& config, std::string bind = "127.0.0.1") {
        int fds[2];
        check(pipe(fds) == 0);
        posix_spawn_file_actions_t actions;
        check(posix_spawn_file_actions_init(&actions) == 0);
        check(posix_spawn_file_actions_adddup2(&actions, fds[1], STDERR_FILENO) == 0);
        check(posix_spawn_file_actions_addclose(&actions, fds[0]) == 0);
        check(posix_spawn_file_actions_addclose(&actions, fds[1]) == 0);
        std::vector<std::string> arguments{executable, "--config", config.string(), "web",
                                            "--bind", std::move(bind), "--port", "0"};
        std::vector<char*> argv;
        for (auto& argument : arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);
        check(posix_spawn(&pid_, executable, &actions, nullptr, argv.data(), environ) == 0);
        posix_spawn_file_actions_destroy(&actions);
        close(fds[1]);
        stderr_ = fds[0];
        std::string line;
        while (line.find('\n') == line.npos) {
            pollfd ready{stderr_, POLLIN, 0};
            check(poll(&ready, 1, 2000) > 0);
            char buffer[512];
            const auto count = read(stderr_, buffer, sizeof buffer);
            check(count > 0);
            line.append(buffer, count);
        }
        check(line.starts_with("Panel Sutge-Render en http://"));
        const auto colon = line.find(':', line.find("//") + 2);
        check(colon != line.npos);
        const auto host = arguments[5] == "0.0.0.0" ? "127.0.0.2" : arguments[5];
        url_ = "http://" + host + line.substr(colon, line.find('\n') - colon);
    }

    ~Panel() {
        kill(pid_, SIGTERM);
        int status = 0;
        check(waitpid(pid_, &status, 0) == pid_ && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        close(stderr_);
    }

    const std::string& url() const { return url_; }

private:
    pid_t pid_ = -1;
    int stderr_ = -1;
    std::string url_;
};

struct Reply {
    long status = 0;
    std::string body;
};

Reply request(const Panel& panel, std::string_view path, const char* data = nullptr,
              const char* host = nullptr) {
    Reply reply;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    check(curl != nullptr);
    const auto url = panel.url() + std::string(path);
    auto* handle = curl.get();
    curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
    curl_easy_setopt(handle, CURLOPT_NOPROXY, "*");
    curl_easy_setopt(handle, CURLOPT_TIMEOUT, 3L);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, +[](char* in, std::size_t size, std::size_t n,
                                                       void* target) -> std::size_t {
        static_cast<std::string*>(target)->append(in, size * n);
        return size * n;
    });
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &reply.body);
    if (data) curl_easy_setopt(handle, CURLOPT_POSTFIELDS, data);
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    if (host) {
        headers.reset(curl_slist_append(nullptr, host));
        curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers.get());
    }
    check(curl_easy_perform(handle) == CURLE_OK);
    check(curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &reply.status) == CURLE_OK);
    return reply;
}

std::string csrf(std::string_view html) {
    constexpr std::string_view prefix = "name=\"csrf\" value=\"";
    const auto begin = html.find(prefix);
    check(begin != html.npos);
    auto token = html.substr(begin + prefix.size());
    token = token.substr(0, token.find('"'));
    check(token.size() == 32);
    return "csrf=" + std::string(token);
}

} // namespace

int main(int argc, char** argv) {
    check(argc == 3);
    char directory[] = "/tmp/sutge-web-test-XXXXXX";
    check(mkdtemp(directory) != nullptr);
    const auto config = std::filesystem::path(directory) / "settings.conf";
    const auto alsa = std::filesystem::path(directory) / "alsa.conf";
    std::ofstream(alsa) << R"(
ctl.hw {
    @args [ CARD ]
    @args.CARD { type string }
    type sutge_test
    card $CARD
}
)";
    check(setenv("ALSA_CONFIG_PATH", alsa.c_str(), 1) == 0);
    check(setenv("ALSA_PLUGIN_DIR", argv[2], 1) == 0);
    const std::string form = "&device=hw%3ACARD%3DTEST%2CDEV%3D0&dsd=dop&buffer_ms=240"
                             "&period_ms=30&http_stall_seconds=3&http_retries=2";
    check(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    {
        const Panel panel(argv[1], config);
        const auto first = request(panel, "/");
        check(first.status == 200 && first.body.find("Ajustes del motor") != first.body.npos);
        check(request(panel, "/", nullptr, "Host: foreign.example").status == 403);
        check(request(panel, "/settings", ("csrf=wrong" + form).c_str()).status == 403);
        check(!std::filesystem::exists(config));
        const auto token = csrf(first.body);
        check(request(panel, "/settings", (token + form).c_str()).status == 303);
        auto settings = sutge::load_settings(config);
        check(settings.audio.device == "hw:CARD=TEST,DEV=0");
        check(settings.audio.dsd == sutge::DsdOutput::dop);
        check(settings.audio.buffer_ms == 240 && settings.audio.period_ms == 30);
        check(settings.audio.http_stall_seconds == 3 && settings.audio.http_retries == 2);
        auto invalid = form;
        invalid.replace(invalid.find("period_ms=30"), 12, "period_ms=180");
        check(request(panel, "/settings", (token + invalid).c_str()).status == 400);
        check(sutge::load_settings(config).audio.period_ms == 30);
        check(request(panel, "/settings", std::string(5000, 'x').c_str()).status == 413);

        const auto mixer = token + "&device=hw%3ACARD%3DTEST%2CDEV%3D0&target=";
        check(request(panel, "/mixer-select", (mixer + "&element=0%3AUSB+Output").c_str()).status == 303);
        check((sutge::load_settings(config).mixer == sutge::MixerElementId{"USB Output", 0}));
        check(request(panel, "/volume", (mixer + "&volume=25").c_str()).status == 400);
        const auto selected = mixer + "0%3AUSB+Output";
        check(request(panel, "/volume", (selected + "&volume=25").c_str()).status == 303);
        check(request(panel, "/mute", (selected + "&mute=1").c_str()).status == 303);
        const auto updated = request(panel, "/");
        check(updated.body.find("name=\"volume\" value=\"25\"") != updated.body.npos);
        check(updated.body.find("Activar sonido") != updated.body.npos);
    }
    {
        const Panel panel(argv[1], config, "0.0.0.0");
        const auto saved = request(panel, "/");
        check(saved.status == 200 && saved.body.find("value=\"240\"") != saved.body.npos);
        check(request(panel, "/", nullptr, "Host: foreign.example").status == 403);
        check(request(panel, "/", nullptr, "Host: 127.0.0.1").status == 403);
        check(request(panel, "/settings", form.c_str() + 1).status == 403);
        const auto update = csrf(saved.body) + form;
        check(request(panel, "/settings", update.c_str(), "Host: foreign.example").status == 403);
        check(request(panel, "/settings", update.c_str()).status == 303);
    }
    curl_global_cleanup();
    std::filesystem::remove_all(directory);
}

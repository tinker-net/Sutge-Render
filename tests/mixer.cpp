#include "mixer.hpp"
#include "server.hpp"

#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <spawn.h>
#include <sys/wait.h>

using namespace sutge;

extern char** environ;

namespace {

template <typename F>
void rejects(F action) {
    try {
        action();
    } catch (const std::exception&) {
        return;
    }
    check(false);
}

int cli(const char* executable, std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), executable);
    std::vector<char*> argv;
    for (auto& argument : arguments) argv.push_back(argument.data());
    argv.push_back(nullptr);
    pid_t pid;
    check(posix_spawn(&pid, executable, nullptr, nullptr, argv.data(), environ) == 0);
    int status;
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    return WEXITSTATUS(status);
}

} // namespace

int main(int argc, char** argv) {
    check(argc == 3);
    char temp[] = "/tmp/sutge-mixer-test-XXXXXX";
    check(mkdtemp(temp) != nullptr);
    const auto config = std::filesystem::path(temp) / "alsa.conf";
    std::ofstream(config) << R"(
ctl.hw {
    @args [ CARD ]
    @args.CARD { type string }
    type sutge_test
    card $CARD
}
)";
    check(setenv("ALSA_CONFIG_PATH", config.c_str(), 1) == 0);
    check(setenv("ALSA_PLUGIN_DIR", argv[1], 1) == 0);
    const auto plugin = std::filesystem::path(argv[1]) / "libasound_module_ctl_sutge_test.so";
    // Keep the mock card's registers across the short-lived ALSA handles.
    auto* loaded = dlopen(plugin.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!loaded) std::cerr << dlerror() << '\n';
    check(loaded != nullptr);

    HardwareMixer mixer("hw:CARD=TEST,DEV=0");
    const auto list = mixer.elements();
    check(list.size() == 1 && list[0].id.name == "USB Output");
    check(list[0].centidb && list[0].centidb->minimum == -6000 && list[0].centidb->maximum == 0);
    auto state = mixer.state();
    check(state.percent == 70 && state.centidb == -1800 && state.muted == false);
    mixer.set_volume(40);
    state = mixer.state();
    check(state.percent == 40 && state.centidb == -3600);
    mixer.set_centidb(-1900);
    check(mixer.state().centidb == -1900);
    mixer.set_mute(true);
    check(mixer.state().muted == true);
    mixer.set_mute(false);
    check(mixer.state().muted == false);
    rejects([&] { mixer.set_volume(101); });
    rejects([&] { mixer.set_centidb(1); });
    check(mixer.state().centidb == -1900);

    const HardwareMixer multi("hw:DEV=0,CARD=MULTI");
    check(multi.elements().size() == 2);
    rejects([&] { multi.state(); });
    HardwareMixer named("hw:MULTI,0", MixerElementId{"Line Out ", 0});
    check(named.state().percent == 40 && !named.state().centidb && !named.state().muted);
    named.set_volume(60);
    check(named.state().percent == 60);
    rejects([&] { named.set_mute(true); });
    rejects([&] { named.set_centidb(-2400); });
    rejects([] { HardwareMixer("hw:MULTI,0", MixerElementId{"Line Out", 0}).state(); });
    check(HardwareMixer("hw:ABSENT,0").elements().empty());
    rejects([] { HardwareMixer("hw:ABSENT,0").state(); });
    rejects([] { HardwareMixer("default"); });

    check(cli(argv[2], {"mixer", "hw:TEST,0", "get"}) == 0);
    check(cli(argv[2], {"mixer", "hw:ABSENT,0", "list"}) == 0);
    check(cli(argv[2], {"mixer", "hw:ABSENT,0", "set", "50"}) == 1);
    check(cli(argv[2], {"mixer", "hw:TEST,0", "set", "120"}) == 2);
    check(cli(argv[2], {"mixer", "hw:MULTI,0", "--control", "Line Out ", "0", "set", "50"}) == 0);

    dlclose(loaded);
    std::filesystem::remove_all(temp);
}

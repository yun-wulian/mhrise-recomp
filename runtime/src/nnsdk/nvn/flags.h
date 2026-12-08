#pragma once
// Live switches: a line "name = 1" in <datos>/mhr.ini (what the settings menu writes; ini.h), or an empty file with that
// name in the data folder (`adb shell touch <datos>/<name>`, `rm` to go back), changes a behaviour without reinstalling
// or restarting the game. The ini wins when it names the switch. Handy to compare an optimisation with and without it
// in the same scene, and to turn it off if something goes wrong.
// Cada interruptor mira su fichero al usarse la primera vez; después los mira todos un hilo propio ("Interruptores")
// una vez por segundo, con un solo readdir de la carpeta de datos, y anota los cambios en el log. Antes cada uno hacía
// su access() en el hilo que lo leía: ~75 búsquedas por segundo en la SD (FUSE → MediaProvider → exFAT) desde el
// executor, el hilo del juego y el del audio, de 0,2-3 ms cada una y paradas del todo cuando la SD se atasca.

#include <dirent.h>
#include <pthread.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "nnsdk/ini.h"
#include "nnsdk/nvn/nvn.h"

namespace nvn {

class LiveFlag {
public:
    explicit LiveFlag(const char* name);
    bool get() const { return value_.load(std::memory_order_relaxed); }
    const char* name() const { return name_; }
    // Desde el hilo de los interruptores.
    void set(bool v) {
        if (v != value_.exchange(v, std::memory_order_relaxed)) NVN_LOG("switch %s: %s\n", name_, v ? "on" : "off");
    }

private:
    const char* name_;
    std::atomic<bool> value_{false};
};

// Los interruptores creados y el hilo que los mira. Nunca se destruye: el hilo sigue hasta que muere el proceso.
class LiveFlags {
public:
    static LiveFlags& instance() {
        static LiveFlags* flags = new LiveFlags;
        return *flags;
    }
    bool register_flag(LiveFlag* flag, const char* name, bool* verbose_out) {
        std::lock_guard lock(mutex_);
        if (!loaded_initial_) {
            loaded_initial_ = true;
            const char* env = getenv("NIER_DATA");
            const std::string data = env ? env : ".";
            if (DIR* dir = opendir(data.c_str())) {
                while (const dirent* e = readdir(dir)) initial_present_.insert(e->d_name);
                closedir(dir);
            }
            initial_values_ = ::nnsdk::ini::read();
            initial_verbose_ = ::nnsdk::ini::on(initial_values_, "verbose_log", initial_present_.count("verbose_log") != 0);
        }
        const bool v = ::nnsdk::ini::on(initial_values_, name, initial_present_.count(name) != 0);
        if (verbose_out) *verbose_out = initial_verbose_;
        flags_.push_back(flag);
        if (!started_) {
            started_ = true;
            std::thread([this] { run(); }).detach();
        }
        return v;
    }

private:
    LiveFlags() = default;
    void run() {
#if defined(__ANDROID__) || defined(__linux__)
        pthread_setname_np(pthread_self(), "Interruptores");
#endif
        const char* env = getenv("NIER_DATA");
        const std::string data = env ? env : ".";
        std::unordered_set<std::string> present;
        std::vector<LiveFlag*> flags;
        ::nnsdk::ini::Values values;
        long long stamp = -1;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            DIR* dir = opendir(data.c_str());
            if (!dir) continue;  // la SD no responde: se quedan como estaban
            present.clear();
            while (const dirent* e = readdir(dir)) present.insert(e->d_name);
            closedir(dir);
            if (const long long now = ::nnsdk::ini::stamp(); now != stamp) {  // (read again only when it changed)
                stamp = now;
                values = ::nnsdk::ini::read();
            }
            {
                std::lock_guard lock(mutex_);
                flags = flags_;
            }
            for (LiveFlag* f : flags) f->set(::nnsdk::ini::on(values, f->name(), present.count(f->name()) != 0));
        }
    }

    std::mutex mutex_;
    std::vector<LiveFlag*> flags_;
    ::nnsdk::ini::Values initial_values_;
    std::unordered_set<std::string> initial_present_;
    bool loaded_initial_ = false;
    bool initial_verbose_ = false;
    bool started_ = false;
};

inline LiveFlag::LiveFlag(const char* name) : name_(name) {
    bool verbose = false;
    const bool v = LiveFlags::instance().register_flag(this, name_, &verbose);
    value_.store(v, std::memory_order_relaxed);
    if (v || verbose) NVN_LOG("switch %s: %s\n", name_, v ? "on" : "off");
}

}  // namespace nvn

// true if mhr.ini turns it on (or, without it there, <NIER_DATA>/<name> exists); `name` is a literal (a file name, no
// '/'). Reading it is an atomic load: fine on any path, per draw too.
#define NVN_FLAG(nombre)                     \
    ([]() -> bool {                          \
        static ::nvn::LiveFlag flag(nombre); \
        return flag.get();                   \
    }())

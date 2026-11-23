// ps2x_build - the build wizard's engine, headless.
//
// RecompLauncher's setup step (`prepare`) runs this before the first start: the
// player points it at their own disc image, it extracts and builds the game in
// the release folder, and prints the `progress <0..1> <text>` lines the launcher
// shows. Nothing derived from the game ships in a release; it is made here, on
// the player's own machine, from their own copy.
//
// The same engine drives the launcher's build wizard (builder.cpp), so a change
// to one front end is a change to the other.
//
//   ps2x_build --prepare --game <disc image> [--id lcs] [--source <dir>]
//   ps2x_build <port dir> <disc image> [game id]        (the harness form)
//
// Exit 0 when the build finished, anything else when it did not.
#include "builder.h"
#include "platform.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace
{
    void progress(double fraction, const std::string &text)
    {
        if (fraction < 0.0)
            fraction = 0.0;
        if (fraction > 1.0)
            fraction = 1.0;
        std::printf("progress %.3f %s\n", fraction, text.c_str());
        std::fflush(stdout);
    }

    // A release keeps the port's source beside this program, in src/.
    std::string defaultSourceDir()
    {
        const std::string dir = platform::executableDirectory();
        if (dir.empty())
            return "src";
        return (std::filesystem::path(dir) / "src").string();
    }

    // The runner a finished build leaves behind, with the extension this platform
    // gives it, so the launcher knows where Play starts.
    std::string builtProgram(const std::string &portDir)
    {
        std::string runner = builder::builtRunner(portDir);
#if defined(_WIN32)
        runner += ".exe";
#endif
        return runner;
    }

    // `--optimize`: compile the VU programs recorded during play into the build,
    // then relink. This is the launcher's "Optimize" without the window, for a
    // RecompLauncher install where setup is the only other way to trigger it.
    int optimize(const std::string &portDir)
    {
        if (!builder::vuRecordingsPending(portDir))
        {
            std::printf("No new VU programs to compile.\n");
            progress(1.0, "Nothing to do");
            return 0;
        }
        progress(0.05, "Compiling the VU programs recorded during play");
        builder::Callbacks callbacks;
        callbacks.onLine = [](const std::string &line)
        {
            std::printf("%s\n", line.c_str());
            std::fflush(stdout);
        };
        if (!builder::optimize(portDir, callbacks))
        {
            std::fprintf(stderr, "error: the VU programs could not be compiled\n");
            return 1;
        }
        progress(1.0, "Ready");
        return 0;
    }

    // Keep the game self-contained: with portable.txt beside the runner, its
    // settings, saves and generated prompt art stay inside the install folder,
    // which is what the launcher's config/saves entries describe.
    void makePortable(const std::string &portDir)
    {
        std::error_code ec;
        const std::filesystem::path marker =
            std::filesystem::path(builder::builtRunner(portDir)).parent_path() / "portable.txt";
        std::filesystem::create_directories(marker.parent_path(), ec);
        std::ofstream out(marker, std::ios::trunc);
        if (out)
            out << "This folder is self-contained: settings, saves and generated\n"
                   "prompt art stay beside the game.\n";
    }
}

int main(int argc, char **argv)
{
    std::string portDir;
    std::string image;
    std::string gameId;
    bool prepare = false;
    bool optimizeRecordings = false;
    bool play = false;
    std::vector<std::string> gameArgs;

    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i] ? argv[i] : "";
        if (arg == "--prepare")
        {
            prepare = true;
            continue;
        }
        if (arg == "--optimize")
        {
            optimizeRecordings = true;
            continue;
        }
        // --play [--source <dir>] -- <game arguments...>: everything after `--`
        // goes to the game unchanged.
        if (arg == "--play")
        {
            play = true;
            continue;
        }
        if (arg == "--" && play)
        {
            for (++i; i < argc; ++i)
                gameArgs.emplace_back(argv[i] ? argv[i] : "");
            break;
        }
        if ((arg == "--game" || arg == "--iso" || arg == "--image") && i + 1 < argc)
        {
            image = argv[++i] ? argv[i] : "";
            continue;
        }
        if ((arg == "--id" || arg == "--game-id") && i + 1 < argc)
        {
            gameId = argv[++i] ? argv[i] : "";
            continue;
        }
        if ((arg == "--source" || arg == "--port") && i + 1 < argc)
        {
            portDir = argv[++i] ? argv[i] : "";
            continue;
        }
        if (arg == "-h" || arg == "--help")
        {
            std::printf("usage: ps2x_build --prepare --game <disc image> [--id <game>] [--source <dir>]\n"
                        "       ps2x_build --optimize [--source <dir>]\n"
                        "       ps2x_build --play [--source <dir>] -- <game arguments>\n"
                        "       ps2x_build <port dir> <disc image> [game id]\n");
            return 0;
        }
        // Positional arguments: the harness form.
        if (!arg.empty() && arg[0] != '-')
        {
            if (portDir.empty())
                portDir = arg;
            else if (image.empty())
                image = arg;
            else if (gameId.empty())
                gameId = arg;
        }
    }

    if (portDir.empty())
        portDir = defaultSourceDir();

    // --optimize: compile the VU programs the game recorded while it was played.
    // A build can only compile what it has seen; anything else runs interpreted
    // (about ten times slower) until this runs.
    if (optimizeRecordings && !prepare)
        return optimize(portDir);

    // --play: RecompLauncher's Play. A player there has no Optimize button, so
    // VU programs first met in play used to stay interpreted (about ten times
    // slower) for good - the "lag downtown" reports. Compile what the last
    // session recorded (nothing to do, and instant, on most starts), then run
    // the game and hand back its exit code. A failed compile never blocks play.
    if (play)
    {
        if (builder::vuRecordingsPending(portDir) && optimize(portDir) != 0)
            std::fprintf(stderr, "warning: playing with the recorded VU programs interpreted\n");
        const std::string runner = builtProgram(portDir);
        const int code = platform::runAndWait(runner, gameArgs);
        if (code < 0)
            std::fprintf(stderr, "error: could not start %s\n", runner.c_str());
        return code < 0 ? 1 : code;
    }

    if (image.empty())
    {
        std::fprintf(stderr, "error: no disc image given (--game <image>)\n");
        return 2;
    }

    const builder::Recipe recipe = builder::readRecipe(portDir, gameId);
    if (!recipe.ok)
    {
        std::fprintf(stderr, "error: %s\n", recipe.error.c_str());
        return 3;
    }

    const std::vector<int> steps = builder::plan(false);
    const double stepCount = steps.empty() ? 1.0 : static_cast<double>(steps.size());
    std::string failed;

    builder::Callbacks callbacks;
    callbacks.onStep = [&](int step)
    {
        const auto it = std::find(steps.begin(), steps.end(), step);
        const double index = it == steps.end() ? 0.0 : static_cast<double>(std::distance(steps.begin(), it));
        progress(index / stepCount, builder::stepName(step));
    };
    // The engine's own output carries the detail (a compiler error, which file
    // failed); keep it in the launcher's log, and remember the last line so a
    // failure says why.
    callbacks.onLine = [&](const std::string &line)
    {
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
        if (!line.empty())
            failed = line;
    };

    std::printf("Building %s from %s\n", recipe.directory.c_str(), image.c_str());
    std::fflush(stdout);

    builder::Targets targets;
    if (!builder::run(portDir, image, recipe, targets, callbacks))
    {
        std::fprintf(stderr, "error: the build did not finish%s%s\n", failed.empty() ? "" : ": ",
                     failed.c_str());
        return 1;
    }

    // A build can only compile the VU programs it has seen. If this machine has
    // recordings from play (a re-run of setup, or a copy that changed), compile
    // them now instead of leaving them interpreted.
    if (builder::vuRecordingsPending(portDir))
    {
        progress(0.95, "Compiling the VU programs recorded during play");
        if (!builder::optimize(portDir, callbacks))
        {
            std::fprintf(stderr, "warning: the recorded VU programs could not be compiled; the game runs them interpreted\n");
        }
    }

    makePortable(portDir);
    const std::string program = builtProgram(portDir);
    std::printf("Built %s\n", program.c_str());
    progress(1.0, "Ready");
    (void)prepare;
    return 0;
}

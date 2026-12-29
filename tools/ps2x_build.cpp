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
//   ps2x_build --status [--source <dir>]                (what Play would do)
//   ps2x_build <port dir> <disc image> [game id]        (the harness form)
//
// `--stop-file <path>` ends a build or an optimize when that file appears: a front
// end cannot signal a program on Windows, and a killed build would leave its
// compiler running.
//
// Exit 0 when the build finished, anything else when it did not.
#include "builder.h"
#include "platform.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace
{
    std::atomic<bool> g_stop{false};
    std::atomic<int> g_child{0};

    // Asks for the stop file a few times a second; the engine ends between steps,
    // and the step that is running is ended here.
    void watchStopFile(const std::string &file)
    {
        std::thread([file]
                    {
                        std::error_code ec;
                        for (;;)
                        {
                            if (std::filesystem::exists(std::filesystem::u8path(file), ec))
                            {
                                g_stop = true;
                                builder::stop(g_child);
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(200));
                        } })
            .detach();
    }

    void makeStoppable(builder::Callbacks &callbacks)
    {
        callbacks.keepGoing = [] { return !g_stop.load(); };
        callbacks.childPid = &g_child;
    }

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
        makeStoppable(callbacks);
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
    // What a finished build was made from (build/.ps2x-built: the disc image,
    // the game id, the source revision), so Play can rebuild after an update.
    std::string sourceRevision(const std::string &portDir)
    {
        std::ifstream in(std::filesystem::path(portDir) / "SOURCE_REVISION");
        std::string line;
        std::getline(in, line);
        return line;
    }

    void recordBuild(const std::string &portDir, const std::string &image, const std::string &gameId)
    {
        std::ofstream out(std::filesystem::path(portDir) / "build" / ".ps2x-built", std::ios::trunc);
        if (out)
            out << image << "\n" << gameId << "\n" << sourceRevision(portDir) << "\n";
    }

    // Whether Play must build first. An update unpacks the new release over the
    // install: its source changes and the placeholder replaces the built game,
    // and RecompLauncher does not run setup again - so Play does. Rebuilds when
    // the game is missing or is the placeholder (a few KB; a real build is
    // tens of MB), or was built from other source than this release's.
    bool needsBuild(const std::string &portDir, std::string &image, std::string &gameId)
    {
        std::error_code ec;
        const std::string runner = builtProgram(portDir);
        const auto size = std::filesystem::exists(runner, ec) ? std::filesystem::file_size(runner, ec) : 0;
        std::string recordedImage, recordedId, recordedRevision;
        {
            std::ifstream in(std::filesystem::path(portDir) / "build" / ".ps2x-built");
            std::getline(in, recordedImage);
            std::getline(in, recordedId);
            std::getline(in, recordedRevision);
        }
        const std::string revision = sourceRevision(portDir);
        const bool stale = size < 1024u * 1024u || (!recordedRevision.empty() && recordedRevision != revision);
        if (!stale)
            return false;
        // The disc: as recorded, else as the extraction marker names it (installs
        // from before the record), else the extracted folder itself.
        const std::filesystem::path disc = std::filesystem::path(portDir) / "build" / "disc";
        image = recordedImage;
        if (image.empty() || !std::filesystem::exists(image, ec))
        {
            std::ifstream in(disc / ".ps2x-extracted");
            std::string line;
            std::getline(in, line);
            line = line.substr(0, line.find('|'));
            image = (!line.empty() && std::filesystem::exists(line, ec)) ? line : disc.string();
        }
        gameId = recordedId;
        if (gameId.empty())
        {
            if (std::filesystem::exists(disc / "SLUS_214.23", ec))
                gameId = "lcs";
            else if (std::filesystem::exists(disc / "SLUS_215.90", ec))
                gameId = "vcs";
        }
        return true;
    }

    // A build, as setup runs it: extract (unless the disc is already
    // extracted), recompile, compile, link, then remember what it was built
    // from so Play can rebuild after an update.
    int build(const std::string &portDir, const std::string &image, const std::string &gameId)
    {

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

        makeStoppable(callbacks);

        std::printf("Building %s from %s\n", recipe.directory.c_str(), image.c_str());
        std::fflush(stdout);

        builder::Targets targets;
        if (!builder::run(portDir, image, recipe, targets, callbacks))
        {
            if (g_stop)
            {
                std::fprintf(stderr, "stopped\n");
                return 4;
            }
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
        recordBuild(portDir, image, gameId);
        const std::string program = builtProgram(portDir);
        std::printf("Built %s\n", program.c_str());
        progress(1.0, "Ready");
        return 0;
    }
}

int main(int argc, char **argv)
{
    platform::dropSteamLibraries();
    std::string portDir;
    std::string image;
    std::string gameId;
    bool prepare = false;
    bool optimizeRecordings = false;
    bool play = false;
    bool status = false;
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
        if (arg == "--status")
        {
            status = true;
            continue;
        }
        if (arg == "--stop-file" && i + 1 < argc)
        {
            watchStopFile(argv[++i] ? argv[i] : "");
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
                        "       ps2x_build --status [--source <dir>]\n"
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

    // --status: whether the game is ready to play, for a front end. `built 0` with
    // an image means an update: Play would build again from that.
    if (status)
    {
        std::string image, id;
        const bool needed = needsBuild(portDir, image, id);
        std::error_code ec;
        const bool known = std::filesystem::exists(std::filesystem::path(portDir) / "build" / ".ps2x-built", ec);
        std::printf("built %d\nimage %s\n", needed ? 0 : 1, needed && known ? image.c_str() : "");
        return 0;
    }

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
        std::string rebuildImage, rebuildId;
        if (needsBuild(portDir, rebuildImage, rebuildId))
        {
            // A new download put beside the old one has no disc and no game yet. Building
            // from its empty disc folder only ends in an error about something else.
            std::error_code ec;
            if (rebuildId.empty() || !std::filesystem::exists(rebuildImage, ec))
            {
                std::fprintf(stderr, "error: this folder has not been set up yet: there is no game in it, and no disc to "
                                     "build it from. Open the program named after the game in this folder and choose your "
                                     "disc image (it can also bring your saves from an older folder), or run the setup in "
                                     "RecompLauncher.\n");
                return 5;
            }
            std::printf("The game needs building for this version: building from %s\n", rebuildImage.c_str());
            std::fflush(stdout);
            const int built = build(portDir, rebuildImage, rebuildId);
            if (built != 0)
            {
                std::fprintf(stderr, "error: the update's build did not finish. Run the game's setup in "
                                     "RecompLauncher again (it reads your disc image).\n");
                return built;
            }
        }
        if (builder::vuRecordingsPending(portDir) && optimize(portDir) != 0)
            std::fprintf(stderr, "warning: playing with the recorded VU programs interpreted\n");
        if (g_stop)
            return 4;
        const std::string runner = builtProgram(portDir);
        std::printf("starting %s\n", runner.c_str());
        std::fflush(stdout);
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
    (void)prepare;
    return build(portDir, image, gameId);
}

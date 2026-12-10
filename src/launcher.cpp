// SPDX-License-Identifier: Apache-2.0
#include "launch.h"
#include "dialog.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Double_Window.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Return_Button.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>
#include <FL/fl_ask.H>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char **environ;

struct Job {
    pid_t pid = 0;
    int output = -1;
    std::string name;
    std::string log;
};

class Launcher : public Fl_Double_Window {
public:
    Launcher() : Fl_Double_Window(730, 580, "XJ380Layer")
    {
        Fl::scheme("gtk+");
        auto *files = new Fl_Button(20, 16, 126, 32, "File Manager");
        files->callback([](Fl_Widget *, void *state) {
            static_cast<Launcher *>(state)->run(XJ_FILE_MANAGER);
        }, this);
        auto *terminal = new Fl_Button(156, 16, 112, 32, "Terminal");
        terminal->callback([](Fl_Widget *, void *state) {
            static_cast<Launcher *>(state)->run(XJ_TERMINAL);
        }, this);

        label(20, 67, "Application ELF");
        path_ = new Fl_Input(20, 90, 590, 30);
        auto *browse = new Fl_Button(620, 90, 90, 30, "Browse…");
        browse->callback([](Fl_Widget *, void *state) {
            static_cast<Launcher *>(state)->browse();
        }, this);
        guest_ = new Fl_Check_Button(20, 125, 266, 24, "Read from the guest volume");

        label(20, 158, "Guest working directory");
        cwd_ = new Fl_Input(20, 181, 690, 30);
        cwd_->value("/");
        label(20, 224, "Arguments (one per line)");
        args_ = new Fl_Multiline_Input(20, 247, 335, 72);
        label(375, 224, "Environment (NAME=VALUE per line)");
        env_ = new Fl_Multiline_Input(375, 247, 335, 72);

        offline_ = new Fl_Check_Button(20, 335, 141, 28, "Offline");
        clipboard_ = new Fl_Check_Button(165, 335, 195, 28, "Host clipboard");
        auto *run_button = new Fl_Return_Button(610, 332, 100, 34, "Run");
        run_button->callback([](Fl_Widget *, void *state) {
            static_cast<Launcher *>(state)->run(nullptr);
        }, this);

        label(20, 385, "Jobs");
        label(296, 385, "Selected job output");
        jobs_ = new Fl_Hold_Browser(20, 408, 262, 152);
        jobs_->format_char(0);
        jobs_->callback([](Fl_Widget *, void *state) {
            static_cast<Launcher *>(state)->show_log();
        }, this);
        log_ = new Fl_Text_Display(296, 408, 414, 152);
        log_->buffer(log_buffer_);
        log_->textfont(FL_COURIER);
        resizable(log_);
        size_range(730, 580);
        end();
        Fl::add_timeout(0.1, tick, this);
    }

    ~Launcher() override
    {
        Fl::remove_timeout(tick, this);
        log_->buffer(nullptr);
        delete log_buffer_;
        for (const Job &job : runs_) {
            if (job.output >= 0)
                close(job.output);
        }
    }

private:
    Fl_Input *path_, *cwd_;
    Fl_Multiline_Input *args_, *env_;
    Fl_Check_Button *guest_, *offline_, *clipboard_;
    Fl_Hold_Browser *jobs_;
    Fl_Text_Display *log_;
    Fl_Text_Buffer *log_buffer_ = new Fl_Text_Buffer;
    std::vector<Job> runs_;

    static void label(int x, int y, const char *text)
    {
        auto *box = new Fl_Box(x, y, 330, 20, text);
        box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    }

    void browse()
    {
        if (guest_->value()) {
            char file[XJ_PATH];
            const char *initial = *path_->value() ? path_->value() : cwd_->value();
            int error = choose_guest_file(false, "Select an XJ380 application", initial, file);
            if (error)
                fl_alert("Could not open the guest volume. %s", strerror(-error));
            else if (*file)
                path_->value(file);
            return;
        }
        Fl_Native_File_Chooser chooser(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.title("Select an XJ380 application");
        chooser.filter("ELF applications\t*.elf");
        if (chooser.show() == 0) {
            path_->value(chooser.filename());
            guest_->value(0);
        }
    }

    static void append_lines(std::vector<std::string> &vector, const char *text, bool env)
    {
        const char *start = text;
        while (*start) {
            const char *end = strchr(start, '\n');
            size_t length = end ? static_cast<size_t>(end - start) : strlen(start);
            if (!env || length) {
                if (env)
                    vector.emplace_back("--env");
                vector.emplace_back(start, length);
            }
            if (!end)
                break;
            start = end + 1;
        }
    }

    void run(const char *shortcut)
    {
        const char *application = shortcut ? shortcut : path_->value();
        if (!*application) {
            fl_alert("Choose an XJ380 application.");
            return;
        }
        std::vector<std::string> args{"xj380"};
        if (shortcut || guest_->value())
            args.emplace_back("--guest");
        if (offline_->value())
            args.emplace_back("--offline");
        if (clipboard_->value())
            args.emplace_back("--host-clipboard");
        if (*cwd_->value()) {
            args.emplace_back("--cwd");
            args.emplace_back(cwd_->value());
        }
        append_lines(args, env_->value(), true);
        args.emplace_back("--");
        args.emplace_back(application);
        if (!shortcut)
            append_lines(args, args_->value(), false);

        std::vector<char *> argv;
        for (auto &entry : args)
            argv.push_back(entry.data());
        argv.push_back(nullptr);

        char self[4096];
        ssize_t size = readlink("/proc/self/exe", self, sizeof(self) - 1);
        std::string runner = "xj380";
        if (size > 0) {
            self[size] = 0;
            char *slash = strrchr(self, '/');
            if (slash)
                runner.insert(0, self, slash - self + 1);
        }

        int channel[2];
        if (pipe2(channel, O_CLOEXEC) < 0) {
            fl_alert("Could not capture app output. %s", strerror(errno));
            return;
        }
        int error = 0;
        for (int &fd : channel) {
            if (fd <= STDERR_FILENO) {
                int copy = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
                if (copy < 0) {
                    error = errno;
                    break;
                }
                close(fd);
                fd = copy;
            }
        }
        if (!error && fcntl(channel[0], F_SETFL, O_NONBLOCK) < 0)
            error = errno;
        pid_t pid = 0;
        posix_spawn_file_actions_t actions;
        if (!error)
            error = posix_spawn_file_actions_init(&actions);
        if (!error) {
            error = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
            if (!error)
                error = posix_spawn_file_actions_adddup2(&actions, channel[1], STDOUT_FILENO);
            if (!error)
                error = posix_spawn_file_actions_adddup2(&actions, channel[1], STDERR_FILENO);
            if (!error)
                error = posix_spawnp(&pid, runner.c_str(), &actions, nullptr, argv.data(), environ);
            posix_spawn_file_actions_destroy(&actions);
        }
        close(channel[1]);
        if (error) {
            close(channel[0]);
            fl_alert("Could not start xj380. %s", strerror(error));
            return;
        }
        std::string name = application;
        name.erase(0, name.find_last_of('/') + 1);
        runs_.push_back({pid, channel[0], name, {}});
        jobs_->add((name + "  ·  Running").c_str());
        jobs_->select(jobs_->size());
        show_log();
    }

    void show_log()
    {
        int row = jobs_->value();
        log_buffer_->text(row ? runs_[row - 1].log.c_str() : "");
        log_->scroll(log_buffer_->count_lines(0, log_buffer_->length()), 0);
    }

    static void tick(void *state)
    {
        auto *window = static_cast<Launcher *>(state);
        window->poll();
        Fl::repeat_timeout(0.1, tick, state);
    }

    void poll()
    {
        bool changed = false;
        for (size_t i = 0; i < runs_.size(); i++) {
            Job &job = runs_[i];
            if (job.output >= 0) {
                char data[4096];
                for (unsigned read_count = 0; read_count < 8; read_count++) {
                    ssize_t count = read(job.output, data, sizeof(data));
                    if (count > 0) {
                        for (ssize_t j = 0; j < count; j++) {
                            if (data[j] == '\0')
                                data[j] = '?';
                        }
                        job.log.append(data, count);
                        if (job.log.size() > 65536)
                            job.log.erase(0, job.log.size() - 65536);
                        changed |= jobs_->value() == static_cast<int>(i + 1);
                    } else {
                        if (!count || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                            close(job.output);
                            job.output = -1;
                        }
                        break;
                    }
                }
            }
            if (!job.pid)
                continue;
            int status;
            pid_t result = waitpid(job.pid, &status, WNOHANG);
            if (!result || (result < 0 && errno == EINTR))
                continue;
            job.pid = 0;
            std::string state = "  ·  Unavailable";
            if (result > 0 && WIFEXITED(status))
                state = "  ·  Exit " + std::to_string(WEXITSTATUS(status));
            if (result > 0 && WIFSIGNALED(status))
                state = "  ·  Signal " + std::to_string(WTERMSIG(status));
            jobs_->text(i + 1, (job.name + state).c_str());
        }
        if (changed)
            show_log();
    }
};

int main(int argc, char **argv)
{
    if (argc == 5 && !strcmp(argv[1], "--file-dialog")) {
        Fl::scheme("gtk+");
        char path[XJ_PATH];
        int error = choose_guest_file(!strcmp(argv[2], "save"), argv[3], argv[4], path);
        if (error) {
            fprintf(stderr, "xj380: file dialog: %s\n", strerror(-error));
            return 1;
        }
        return fputs(path, stdout) < 0 || fflush(stdout) < 0;
    }
    Launcher launcher;
    launcher.show();
    return Fl::run();
}

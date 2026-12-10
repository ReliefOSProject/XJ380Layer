// SPDX-License-Identifier: Apache-2.0
#include "dialog.h"

#include <FL/Fl.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Double_Window.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Return_Button.H>
#include <FL/fl_ask.H>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <vector>

class VolumeDialog : public Fl_Double_Window {
public:
    VolumeDialog(struct volume &volume, bool save, const char *title)
        : Fl_Double_Window(550, 360), volume_(volume), save_(save)
    {
        copy_label(*title ? title : save ? "Save to XJ380 volume" : "Open from XJ380 volume");
        auto *up = new Fl_Button(16, 16, 64, 30, "Up");
        up->callback([](Fl_Widget *, void *self) {
            auto &dialog = *static_cast<VolumeDialog *>(self);
            dialog.show_directory(parent(dialog.directory_));
        }, this);
        directory_field_ = new Fl_Input(92, 16, 442, 30);
        directory_field_->readonly(1);
        entries_ = new Fl_Hold_Browser(16, 58, 518, 200);
        entries_->format_char(0);
        entries_->callback([](Fl_Widget *, void *self) {
            static_cast<VolumeDialog *>(self)->select_entry(Fl::event_clicks() != 0);
        }, this);
        path_ = new Fl_Input(88, 272, 446, 30, "Path");
        auto *cancel = new Fl_Button(344, 316, 90, 28, "Cancel");
        cancel->callback([](Fl_Widget *, void *self) {
            static_cast<VolumeDialog *>(self)->hide();
        }, this);
        auto *accept = new Fl_Return_Button(444, 316, 90, 28, save ? "Save" : "Open");
        accept->callback([](Fl_Widget *, void *self) {
            static_cast<VolumeDialog *>(self)->submit();
        }, this);
        resizable(entries_);
        size_range(550, 360);
        set_modal();
        end();
    }

    void open(const char *initial)
    {
        char path[XJ_PATH];
        if (!volume_path("/", initial, path)) {
            struct node node;
            if (!volume_stat(&volume_, path, &node) && S_ISDIR(node.mode)) {
                show_directory(path);
            } else {
                auto folder = parent(path);
                if (!show_directory(folder))
                    path_->value(path);
            }
        }
        if (directory_.empty())
            show_directory("/");
        show();
        while (shown())
            Fl::wait();
    }

    const std::string &result() const { return result_; }

private:
    struct Entry {
        std::string name;
        bool directory;
    };

    struct volume &volume_;
    bool save_;
    Fl_Input *directory_field_, *path_;
    Fl_Hold_Browser *entries_;
    std::vector<Entry> entries_data_;
    std::string directory_, result_;

    static std::string parent(const std::string &path)
    {
        return path.substr(0, std::max<std::size_t>(1, path.find_last_of('/')));
    }

    int show_directory(const std::string &directory)
    {
        std::vector<Entry> rows;
        int error = volume_list(&volume_, directory.c_str(), [](void *context, const char *name,
                                                                const struct node *node) {
            static_cast<std::vector<Entry> *>(context)->push_back({name, S_ISDIR(node->mode)});
            return 0;
        }, &rows);
        if (error)
            return error;
        directory_ = directory;
        directory_field_->value(directory_.c_str());
        path_->value("");
        entries_->clear();
        entries_data_ = std::move(rows);
        for (const auto &entry : entries_data_) {
            std::string label = entry.name;
            for (char &byte : label)
                if (static_cast<unsigned char>(byte) < 32)
                    byte = '?';
            if (entry.directory)
                label += '/';
            entries_->add(label.c_str());
        }
        return 0;
    }

    void select_entry(bool activate)
    {
        int row = entries_->value();
        if (!row)
            return;
        const Entry &entry = entries_data_[row - 1];
        path_->value(entry.name.c_str());
        if (activate)
            submit();
    }

    void submit()
    {
        char path[XJ_PATH];
        int error = volume_path(directory_.c_str(), path_->value(), path);
        if (!error) {
            struct node node;
            error = volume_stat(&volume_, path, &node);
            if (!error && S_ISDIR(node.mode)) {
                error = show_directory(path);
                if (!error)
                    return;
            } else if (save_ && error == -ENOENT) {
                error = volume_stat(&volume_, parent(path).c_str(), &node);
                if (!error && !S_ISDIR(node.mode))
                    error = -ENOTDIR;
            }
        }
        if (error) {
            fl_alert("%s", strerror(-error));
            return;
        }
        result_ = path;
        hide();
    }
};

int choose_guest_file(bool save, const char *title, const char *initial, char result[XJ_PATH])
{
    struct volume volume;
    int error = volume_open(&volume);
    if (error)
        return error;
    VolumeDialog dialog(volume, save, title);
    dialog.open(initial);
    memcpy(result, dialog.result().c_str(), dialog.result().size() + 1);
    volume_close(&volume);
    return 0;
}

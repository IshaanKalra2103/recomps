// Launching as a Mac app (double-clicked, no command line): find the game folder, asking once
// with a folder picker and remembering the answer.
#import <AppKit/AppKit.h>
#include <stdio.h>
#include <sys/stat.h>

#include <string>
#include <vector>

#include "mac_app.h"

namespace app {
namespace {

bool valid(const std::string& p) {
    struct stat st;
    return !p.empty() && stat((p + "/Binaries/DP.exe").c_str(), &st) == 0;
}

std::string read_saved(const std::string& cfg) {
    FILE* f = fopen(cfg.c_str(), "r");
    if (!f) return "";
    char buf[4096];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    std::string p(buf, n);
    while (!p.empty() && (p.back() == '\n' || p.back() == '\r' || p.back() == ' ')) p.pop_back();
    return p;
}

void save(const std::string& cfg, const std::string& path) {
    if (FILE* f = fopen(cfg.c_str(), "w")) {
        fprintf(f, "%s\n", path.c_str());
        fclose(f);
    }
}

}  // namespace

std::string find_game_root(const std::string& user_root) {
    std::string cfg = user_root + "/game_path.txt";
    std::string saved = read_saved(cfg);
    if (valid(saved)) return saved;

    std::vector<std::string> candidates;
    if (const char* home = getenv("HOME")) {
        // Steam's default library location (a Windows install copied or downloaded there).
        candidates.push_back(std::string(home) + "/Library/Application Support/Steam/steamapps/common/Deadpool");
        candidates.push_back(std::string(home) + "/Games/Deadpool");
    }
    @autoreleasepool {
        NSString* beside = [[[NSBundle mainBundle] bundlePath] stringByDeletingLastPathComponent];
        candidates.push_back(std::string(beside.UTF8String) + "/Deadpool");
        candidates.push_back(std::string(beside.UTF8String) + "/game-files/Deadpool");
    }
    for (auto& c : candidates) {
        if (valid(c)) {
            save(cfg, c);
            return c;
        }
    }

    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        [NSApp activateIgnoringOtherApps:YES];
        for (;;) {
            NSOpenPanel* panel = [NSOpenPanel openPanel];
            panel.canChooseDirectories = YES;
            panel.canChooseFiles = NO;
            panel.allowsMultipleSelection = NO;
            panel.message = @"Choose the Deadpool PC game folder (the one containing Binaries and TransGame).";
            panel.prompt = @"Use This Folder";
            if ([panel runModal] != NSModalResponseOK) return "";
            std::string path = panel.URL.path.UTF8String;
            // Accept the Binaries folder itself too.
            if (!valid(path) && valid(path + "/..")) path = [panel.URL.path stringByDeletingLastPathComponent].UTF8String;
            if (valid(path)) {
                save(cfg, path);
                return path;
            }
            NSAlert* alert = [NSAlert new];
            alert.messageText = @"That isn't the Deadpool game folder";
            alert.informativeText = @"The folder must contain Binaries/DP.exe from the PC version of Deadpool.";
            [alert addButtonWithTitle:@"Choose Again"];
            [alert addButtonWithTitle:@"Quit"];
            if ([alert runModal] != NSAlertFirstButtonReturn) return "";
        }
    }
}

}  // namespace app

#include "workspace_disk.hpp"
#include <cstdlib>
#ifdef _WIN32
#include <process.h>
#else
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

using namespace workspace_disk;

void require(bool condition) {
    if (!condition) throw std::runtime_error("unexpected transaction state");
}

int main(int argc, char** argv) try {
    if (argc == 3) {
        WorkspaceGuard guard(argv[2]);
        if (std::string(argv[1]) == "lock") return 0;
        const auto a = guard.root / "a.vsl", b = guard.root / "b.vsl";
        const Inputs inputs{{a, {'a'}}, {b, {'b'}}};
        Transaction tx(inputs, guard.root);
        tx.add(guard.root / "created", {'n'});
        tx.add(a, {'x'}, true);
        tx.add(b, {'y'}, true);
        tx.commit([&](const fs::path& path) { if (path == b) std::_Exit(7); });
        return 2;
    }
    auto root = fs::canonical(fs::temp_directory_path()) /
                ("vsl-disk-test-" + std::to_string(std::random_device{}()));
    require(fs::create_directory(root));
    const auto a = root / "a.vsl", b = root / "b.vsl", journal = root / "undo";
    const auto backup = root / "new" / "backup";
    std::ofstream(a) << 'a';
    std::ofstream(b) << 'b';
    std::ofstream(journal) << 'j';
    const Inputs inputs{{a, {'a'}}, {b, {'b'}}};
    auto child = [&](std::string mode) {
        auto exe = fs::absolute(argv[0]).string();
        auto dir = root.string();
#ifdef _WIN32
        const auto name = "\"" + exe + "\"", quoted = "\"" + dir + "\"";
        return static_cast<int>(_spawnl(_P_WAIT, exe.c_str(), name.c_str(), mode.c_str(), quoted.c_str(), nullptr));
#else
        char* args[] = {exe.data(), mode.data(), dir.data(), nullptr};
        pid_t pid;
        int status;
        require(posix_spawn(&pid, exe.c_str(), nullptr, nullptr, args, environ) == 0);
        require(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
        return WEXITSTATUS(status);
#endif
    };
    {
    WorkspaceGuard guard(root);
    require(child("lock") == 1);
    for (int fail = 0; fail < 4; ++fail) {
        Transaction tx(inputs, root);
        tx.add(backup, {'x'});
        tx.add(a, {'y'}, true);
        tx.add(journal, {'z'});
        tx.add(b, {'w'}, true);
        int index = 0;
        bool failed = false;
        try {
            tx.commit([&](const fs::path&) {
                if (index++ == fail) throw std::runtime_error("injected");
            });
        } catch (const std::runtime_error& e) {
            failed = std::string(e.what()) == "injected";
        }
        require(failed && !fs::exists(backup.parent_path()));
        require(snapshot(a) == Bytes{'a'} && snapshot(b) == Bytes{'b'} && snapshot(journal) == Bytes{'j'});
        require(std::distance(fs::directory_iterator(root), fs::directory_iterator()) == 4);
    }
    Transaction changed(inputs, root);
    changed.add(a, {'x'}, true);
    changed.add(b, {'y'}, true);
    bool failed = false;
    try {
        changed.commit([&](const fs::path& path) {
            if (path == b) std::ofstream(b) << 'e';
        });
    } catch (const std::runtime_error&) { failed = true; }
    require(failed && snapshot(a) == Bytes{'a'} && snapshot(b) == Bytes{'e'});
    Transaction stale(inputs, root);
    stale.add(a, {'x'}, true);
    failed = false;
    try { stale.commit(); } catch (const std::runtime_error&) { failed = true; }
    require(failed && snapshot(a) == Bytes{'a'});
    }
    require(child("lock") == 0);
    std::ofstream(b) << 'b';
    require(child("crash") == 7 && snapshot(a) == Bytes{'x'} && snapshot(root / "created") == Bytes{'n'});
    bool refused = false;
    try { WorkspaceGuard dry(root, true); } catch (const std::runtime_error&) { refused = true; }
    require(refused && snapshot(a) == Bytes{'x'});
    fs::rename(root / "created", root / "saved");
    std::ofstream(root / "created") << 'n';
    refused = false;
    try { WorkspaceGuard conflict(root); } catch (const std::runtime_error&) { refused = true; }
    require(refused && snapshot(root / "created") == Bytes{'n'} && snapshot(a) == Bytes{'x'});
    fs::remove(root / "created");
    fs::rename(root / "saved", root / "created");
    std::ofstream(a) << 'e';
    refused = false;
    try { WorkspaceGuard conflict(root); } catch (const std::runtime_error&) { refused = true; }
    require(refused && snapshot(a) == Bytes{'e'} && fs::exists(Recovery::marker(root)));
    std::ofstream(a) << 'x';
    fs::path staged;
    for (const auto& item : fs::directory_iterator(root)) {
        if (item.is_directory() && fs::exists(item.path() / "old") && !fs::exists(item.path() / "new"))
            staged = item.path();
    }
    require(!staged.empty());
    std::ofstream(staged / "old") << 'u';
    refused = false;
    try { WorkspaceGuard conflict(root); } catch (const std::runtime_error&) { refused = true; }
    require(refused && snapshot(a) == Bytes{'x'} && snapshot(staged / "old") == Bytes{'u'});
    std::ofstream(staged / "old") << 'a';
    std::ofstream(staged / "user") << 'p';
    { WorkspaceGuard restored(root); }
    require(snapshot(staged / "user") == Bytes{'p'});
    fs::remove(staged / "user");
    fs::remove(staged);
    require(snapshot(a) == Bytes{'a'} && snapshot(b) == Bytes{'b'} && !fs::exists(root / "created"));
    require(!fs::exists(Recovery::marker(root)));
    fs::remove(root / ".vsl-workspace.lock");
    fs::remove(a);
    fs::remove(b);
    fs::remove(journal);
    require(fs::remove(root));
    return 0;
} catch (const std::exception& ex) {
    std::cerr << ex.what() << '\n';
    return 1;
}

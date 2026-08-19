// Smoke test for the sandbox ProcessManager (temporary, lives in /tmp).
#include <libriscv/machine.hpp>
#include "process.hpp"
#include <cstdio>
#include <string>
#include <vector>

static std::vector<uint8_t> load_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) { perror("fopen"); return {}; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> buf((size_t)sz);
    if (sz > 0 && fread(buf.data(), 1, (size_t)sz, f) != (size_t)sz) { fclose(f); return {}; }
    fclose(f);
    return buf;
}

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s guest.elf\n", argv[0]); return 2; }
    using namespace sandbox;
    ProcessManager pm;
    pm.install_syscall_handlers();
    auto binary = load_file(argv[1]);
    if (binary.empty()) { fprintf(stderr, "cannot load %s\n", argv[1]); return 2; }
    pm.create_shell(binary);

    pm.push_shell_input("echo hello from guest");
    pm.push_shell_input("pwd");
    pm.push_shell_input("ls");
    pm.push_shell_input("cat /home/readme.txt");
    pm.push_shell_input("cat /home/readme.txt | cat");
    pm.push_shell_input("hello");
    pm.push_shell_input("exit");
    pm.run(1'000'000, 8000);
    fprintf(stderr, "\n--- sandbox run finished ---\n");
    return 0;
}

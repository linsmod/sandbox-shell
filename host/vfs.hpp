#pragma once
// Virtual filesystem for the libriscv sandbox.
// Pure in-memory tree: no OS files, no path escaping.
// Cross-platform (Windows/Linux/macOS) by construction.
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace sandbox {

struct VNode;
using VNodePtr = std::shared_ptr<VNode>;

enum class VType { File, Dir };

struct VNode {
    VType type = VType::Dir;
    std::string name;
    std::string content;
    std::map<std::string, VNodePtr> children;
    VNodePtr parent;

    VNode(VType t, std::string n, VNodePtr p) : type(t), name(std::move(n)), parent(std::move(p)) {}
};

// Split "/a/b/c" -> ["a","b","c"]. Handles repeated slashes and trailing slash.
static std::vector<std::string> vfs_split(const std::string& path) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : path) {
        if (c == '/') {
            if (!cur.empty()) { parts.push_back(cur); cur.clear(); }
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) parts.push_back(cur);
    return parts;
}

class VFS {
public:
    VFS() : m_root(std::make_shared<VNode>(VType::Dir, "/", nullptr)) {
        // Seed a small demo directory tree.
        mkdir_p("/home");
        mkdir_p("/etc");
        mkdir_p("/bin");
        write_file("/etc/motd",
            "Welcome to the libriscv sandbox shell!\n"
            "This filesystem lives entirely in host memory.\n");
        write_file("/home/readme.txt",
            "hello from the virtual filesystem\n"
            "pipe me: cat /home/readme.txt | cat\n");
    }

    // Resolve an absolute path to a node, or nullptr.
    VNodePtr resolve(const std::string& path) const {
        auto parts = vfs_split(path);
        VNodePtr node = m_root;
        for (const auto& p : parts) {
            if (node->type != VType::Dir) return nullptr;
            auto it = node->children.find(p);
            if (it == node->children.end()) return nullptr;
            node = it->second;
        }
        return node;
    }

    // Join cwd + path into an absolute path (normalizes "." and "..").
    std::string absolutize(const std::string& cwd, const std::string& path) const {
        std::string full = path.empty() || path[0] != '/' ? cwd + "/" + path : path;
        std::vector<std::string> stack;
        for (auto& part : vfs_split(full)) {
            if (part == ".") continue;
            if (part == "..") {
                if (!stack.empty()) stack.pop_back();
                continue;
            }
            stack.push_back(part);
        }
        std::string out = "/";
        for (size_t i = 0; i < stack.size(); i++) {
            if (i) out += "/";
            out += stack[i];
        }
        if (out.empty()) out = "/";
        return out;
    }

    // Create directory (and parents). Returns true on success or if exists.
    bool mkdir_p(const std::string& path) {
        auto parts = vfs_split(path);
        VNodePtr node = m_root;
        for (const auto& p : parts) {
            auto it = node->children.find(p);
            if (it == node->children.end()) {
                auto child = std::make_shared<VNode>(VType::Dir, p, node);
                node->children[p] = child;
                node = child;
            } else {
                node = it->second;
            }
        }
        return true;
    }

    // Write file content (creates parents). Returns true.
    bool write_file(const std::string& path, const std::string& content) {
        auto parts = vfs_split(path);
        if (parts.empty()) return false;
        VNodePtr node = m_root;
        for (size_t i = 0; i + 1 < parts.size(); i++) {
            auto it = node->children.find(parts[i]);
            if (it == node->children.end()) {
                auto child = std::make_shared<VNode>(VType::Dir, parts[i], node);
                node->children[parts[i]] = child;
                node = child;
            } else {
                node = it->second;
            }
        }
        auto& name = parts.back();
        auto it = node->children.find(name);
        VNodePtr f;
        if (it != node->children.end() && it->second->type == VType::File) {
            f = it->second;
        } else {
            f = std::make_shared<VNode>(VType::File, name, node);
            node->children[name] = f;
        }
        f->content = content;
        return true;
    }

    // Returns: 0=none, 1=file, 2=dir, -1=not found
    int kind(const std::string& path) const {
        auto n = resolve(path);
        if (!n) return 0;
        return n->type == VType::Dir ? 2 : 1;
    }

    // Read a file into out. Returns bytes read, or -1.
    long read(const std::string& path, std::string& out) const {
        auto n = resolve(path);
        if (!n || n->type != VType::File) return -1;
        out = n->content;
        return (long)out.size();
    }

    // Remove a file or empty dir. Returns true.
    bool remove(const std::string& path) {
        auto parts = vfs_split(path);
        if (parts.empty()) return false;
        VNodePtr node = resolve("/");
        for (size_t i = 0; i + 1 < parts.size(); i++) {
            auto it = node->children.find(parts[i]);
            if (it == node->children.end()) return false;
            node = it->second;
        }
        auto it = node->children.find(parts.back());
        if (it == node->children.end()) return false;
        node->children.erase(it);
        return true;
    }

    // List directory entries, NUL-separated into out. Returns bytes, or -1.
    long readdir(const std::string& path, std::string& out) const {
        auto n = resolve(path);
        if (!n || n->type != VType::Dir) return -1;
        out.clear();
        for (const auto& [name, child] : n->children) {
            out += name;
            out += '\0';
        }
        return (long)out.size();
    }

private:
    VNodePtr m_root;
};

} // namespace sandbox
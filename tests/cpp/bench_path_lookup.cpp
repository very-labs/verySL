// Experiment (result: NEGATIVE, recorded so the decision is reproducible).
//
// Question: could L3 drop its unordered_map<string,u32> path_to_node index and
// answer path->node queries by walking the children tree instead?
//
// Both sides pay the same cost to split the query path into segments; the
// difference is hashing a whole path string once, versus scanning peers at
// each level.
//
// Measured result: the tree walk is slower in EVERY shape, from 2x on the most
// favourable deep-and-narrow tree to ~3400x on a wide one. The direction is
// ruled out; see docs/19 section 14.7.
#include <chrono>
#include <string_view>
typedef unsigned int u32;
#include <cstdio>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

using Clock = std::chrono::steady_clock;
static double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

struct Node { std::string name; u32 parent; };

struct Tree {
    std::vector<Node> nodes;                 // 0 = sentinel root
    std::vector<std::vector<u32>> children;  // node -> child ids
    std::unordered_map<std::string, u32> by_path;
};

// Build a tree with `levels` levels and `branch` children per node.
static Tree build(int levels, int branch) {
    Tree t;
    t.nodes.push_back({"", 0});
    t.children.resize(1);
    std::vector<u32> frontier{0};
    for (int l = 0; l < levels; ++l) {
        std::vector<u32> next;
        for (u32 p : frontier) {
            for (int b = 0; b < branch; ++b) {
                u32 id = (u32)t.nodes.size();
                t.nodes.push_back({"n" + std::to_string(l) + "_" + std::to_string(b), p});
                t.children.resize(t.nodes.size());
                t.children[p].push_back(id);
                next.push_back(id);
            }
        }
        frontier = next;
    }
    // Index every node by its full path.
    for (u32 id = 1; id < t.nodes.size(); ++id) {
        std::string path;
        for (u32 cur = id; cur != 0; cur = t.nodes[cur].parent) {
            path = "/" + t.nodes[cur].name + path;
        }
        t.by_path.emplace(path, id);
    }
    return t;
}

static std::vector<std::string> all_paths(const Tree& t) {
    std::vector<std::string> out;
    for (u32 id = 1; id < t.nodes.size(); ++id) {
        std::string path;
        for (u32 cur = id; cur != 0; cur = t.nodes[cur].parent) {
            path = "/" + t.nodes[cur].name + path;
        }
        out.push_back(path);
    }
    return out;
}

static int g_hits_map = 0, g_hits_tree = 0;

// A: hash the whole path once.
static u32 lookup_map(const Tree& t, const std::string& path) {
    auto it = t.by_path.find(path);
    if (it == t.by_path.end()) return 0;
    ++g_hits_map;
    return it->second;
}

// B: split into segments, then scan peers at each level.
static u32 lookup_tree(const Tree& t, const std::string& path) {
    u32 cur = 0;
    size_t i = 0;
    while (i < path.size()) {
        if (path[i] == '/') { ++i; continue; }
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        const std::string_view seg(path.data() + i, j - i);
        u32 found = 0;
        for (u32 c : t.children[cur]) {
            if (t.nodes[c].name == seg) { found = c; break; }
        }
        if (!found) return 0;
        cur = found;
        i = j;
    }
    ++g_hits_tree;
    return cur;
}

int main() {
    std::printf("%-22s %10s %10s %10s  %s\n", "shape", "nodes", "map_ms", "tree_ms", "verdict");
    struct Shape { int levels; int branch; const char* label; };
    for (Shape s : {Shape{1, 100000, "wide (1x100k)"},
                    Shape{2, 316,    "2 x 316"},
                    Shape{3, 46,     "3 x 46"},
                    Shape{5, 10,     "5 x 10"},
                    Shape{10, 3,     "deep 10 x 3"},
                    Shape{17, 2,     "deep 17 x 2"}}) {
        Tree t = build(s.levels, s.branch);
        auto paths = all_paths(t);

        g_hits_map = g_hits_tree = 0;
        auto t0 = Clock::now();
        for (const auto& p : paths) lookup_map(t, p);
        const double map_ms = ms_since(t0);

        t0 = Clock::now();
        for (const auto& p : paths) lookup_tree(t, p);
        const double tree_ms = ms_since(t0);

        const bool agree = (g_hits_map == g_hits_tree) &&
                           (g_hits_map == (int)paths.size());
        std::printf("%-22s %10zu %10.3f %10.3f  %s (hits %d/%d)\n",
                    s.label, t.nodes.size() - 1, map_ms, tree_ms,
                    tree_ms < map_ms ? "TREE faster" : "MAP faster", g_hits_map, g_hits_tree);
        if (!agree) std::printf("  !! results disagree\n");
    }
    return 0;
}

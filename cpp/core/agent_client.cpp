// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of folder_agent.go agentClient and clientDelivery. The agent channel uses
// the ordinary control wire format, with an optional pack as descriptor 3.

#include "core/agent_client.hpp"

#include "core/control_client.hpp"
#include "core/git_source.hpp"
#include "core/path_util.hpp"
#include "core/sysx.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace ws::agent {
namespace {

constexpr std::string_view kAgentEnv = "BUILD_SNAPSHOTTER_AGENT";
constexpr std::string_view kDefaultSocket = "/run/agent.sock";
constexpr std::string_view kHeadFile = "overlayfs-pipeline-folder-head";

bool oid(std::string_view s) {
    if (s.size() != 40) return false;
    for (char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}
bool request_id(std::string_view s) {
    if (s.size() != 12) return false;
    for (char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}
bool needs_pack(const std::vector<std::string> &args) {
    return !args.empty() && (args[0] == "explain" || args[0] == "sync");
}

// SHA-1 for Go's emptyClientPack. The pack payload itself is exactly the twelve
// bytes below, and Git verifies its trailing SHA-1 before accepting it.
std::array<unsigned char, 20> sha1(std::string_view text) {
    uint32_t h[] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    std::vector<unsigned char> b(text.begin(), text.end());
    const uint64_t bits = static_cast<uint64_t>(b.size()) * 8;
    b.push_back(0x80); while ((b.size() % 64) != 56) b.push_back(0);
    for (int i = 7; i >= 0; --i) b.push_back(static_cast<unsigned char>(bits >> (i * 8)));
    for (std::size_t at = 0; at < b.size(); at += 64) {
        uint32_t w[80]{};
        for (int i = 0; i < 16; ++i) w[i] = (uint32_t(b[at + 4*i]) << 24) | (uint32_t(b[at + 4*i+1]) << 16) | (uint32_t(b[at + 4*i+2]) << 8) | b[at + 4*i+3];
        for (int i = 16; i < 80; ++i) { uint32_t x = w[i-3]^w[i-8]^w[i-14]^w[i-16]; w[i] = (x << 1) | (x >> 31); }
        uint32_t a=h[0], c=h[2], d=h[3], e=h[4], f, k, q=h[1];
        for (int i = 0; i < 80; ++i) { if (i<20) {f=(q&c)|(~q&d);k=0x5a827999;} else if(i<40){f=q^c^d;k=0x6ed9eba1;} else if(i<60){f=(q&c)|(q&d)|(c&d);k=0x8f1bbcdc;} else {f=q^c^d;k=0xca62c1d6;} uint32_t r=((a<<5)|(a>>27))+f+e+k+w[i]; e=d; d=c; c=(q<<30)|(q>>2); q=a; a=r; }
        h[0]+=a; h[1]+=q; h[2]+=c; h[3]+=d; h[4]+=e;
    }
    std::array<unsigned char,20> out{}; for(int i=0;i<5;++i) for(int j=0;j<4;++j) out[4*i+j]=static_cast<unsigned char>(h[i]>>(24-8*j)); return out;
}

int empty_pack() {
    const int fd = ::memfd_create("empty-pack", MFD_CLOEXEC);
    if (fd < 0) return -1;
    const std::string hdr("PACK\0\0\0\2\0\0\0\0", 12);
    const auto digest = sha1(hdr);
    if (::write(fd, hdr.data(), hdr.size()) != static_cast<ssize_t>(hdr.size()) ||
        ::write(fd, digest.data(), digest.size()) != static_cast<ssize_t>(digest.size()) || ::lseek(fd, 0, SEEK_SET) < 0) {
        ::close(fd); return -1;
    }
    return fd;
}

std::vector<std::string> words(std::string_view text) {
    std::vector<std::string> out;
    std::string word;
    for (char c : std::string(text) + " ") {
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
            if (!word.empty()) { out.push_back(std::move(word)); word.clear(); }
        } else {
            word.push_back(c);
        }
    }
    return out;
}

std::vector<std::string> staged_blobs() {
    std::vector<std::string> oids;
    auto diff = git_in_dir("", {"diff-index", "--cached", "--no-renames", "--no-abbrev", "HEAD"});
    if (diff) {
        for (std::string_view line; !diff->empty();) {
            const std::size_t end = diff->find('\n');
            line = std::string_view(*diff).substr(0, end);
            const auto fields = words(line);
            if (fields.size() >= 4 && fields[1] != "160000" && fields[3].find_first_not_of('0') != std::string::npos) oids.push_back(fields[3]);
            if (end == std::string::npos) break;
            diff->erase(0, end + 1);
        }
    } else {
        auto listed = git_in_dir("", {"ls-files", "-s"});
        if (listed) {
            for (std::string_view line; !listed->empty();) {
                const std::size_t end = listed->find('\n');
                line = std::string_view(*listed).substr(0, end);
                const auto fields = words(line);
                if (fields.size() >= 2 && fields[0] != "160000") oids.push_back(fields[1]);
                if (end == std::string::npos) break;
                listed->erase(0, end + 1);
            }
        }
    }
    if (oids.empty()) return {};
    std::string input;
    for (const auto &id : oids) input += id + "\n";
    const auto checked = git_capture({"cat-file", "--batch-check=%(objectname) %(objecttype)"}, input);
    if (checked.code != 0) return {};
    std::vector<std::string> have;
    for (std::size_t begin = 0; begin < checked.out.size();) {
        const std::size_t end = checked.out.find('\n', begin);
        const auto fields = words(std::string_view(checked.out).substr(begin, end == std::string::npos ? std::string::npos : end - begin));
        if (fields.size() == 2 && fields[1] == "blob") have.push_back(fields[0]);
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return have;
}

int pack_delivery(const std::string &gitdir, const std::vector<std::string> &args, std::vector<std::string> &tips) {
    auto refs = git_in_dir("", {"rev-list", "--no-walk", "--all", "--reflog"});
    if (refs) { std::string word; for (char c : *refs + " ") if (c == ' ' || c == '\n' || c == '\t') { if (!word.empty()) { tips.push_back(word); word.clear(); } } else word += c; }
    if (tips.size() > 1) {
        auto independent = git_in_dir("", [&] { std::vector<std::string> a{"merge-base", "--independent"}; a.insert(a.end(), tips.begin(), tips.end()); return a; }());
        if (!independent) return -1;
        tips.clear(); std::string word; for (char c : *independent + " ") if (c == ' ' || c == '\n' || c == '\t') { if (!word.empty()) { tips.push_back(word); word.clear(); } } else word += c;
    }
    if (args.size() > 1 && args[0] == "explain" && oid(args[1]) && std::find(tips.begin(), tips.end(), args[1]) == tips.end()) tips.push_back(args[1]);
    if (tips.size() > 1024) tips.clear();
    std::vector<std::string> revs = tips;
    const auto head = gitdir + "/" + std::string(kHeadFile);
    if (int hfd = ::open(head.c_str(), O_RDONLY | O_CLOEXEC); hfd >= 0) {
        char data[8192]; const ssize_t n = ::read(hfd, data, sizeof data); ::close(hfd);
        if (n > 0) { std::string text(data, n), word; for (char c : text + " ") if (c == ' ' || c == '\n' || c == '\t') { if (!word.empty()) { if (git_in_dir("", {"cat-file", "-e", word + "^{commit}"})) revs.push_back("^" + word); word.clear(); } } else word += c; }
    }
    const auto staged = staged_blobs();
    revs.insert(revs.end(), staged.begin(), staged.end());
    std::string input; for (const auto &r : revs) input += r + "\n";
    const GitCaptured packed = git_capture({"pack-objects", "--stdout", "--revs", "--local", "-q"}, input);
    if (packed.code != 0) return -1;
    const int fd = ::memfd_create("objects", MFD_CLOEXEC); if (fd < 0) return -1;
    if (::write(fd, packed.out.data(), packed.out.size()) != static_cast<ssize_t>(packed.out.size()) || ::lseek(fd, 0, SEEK_SET) < 0) { ::close(fd); return -1; }
    return fd;
}

} // namespace

int main(int argc, char **argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    const auto fail = [](std::string_view message, int code) {
        const std::string invocation = control::new_request_id();
        std::fputs(slog_text_line(message,
                                  {{"component", "workspaced"}, {"op", "agent"},
                                   {"request", invocation}, {"invocation", invocation},
                                   {"pid", std::to_string(static_cast<long>(::getpid()))},
                                   {"exit", std::to_string(code)}})
                       .c_str(), stderr);
        return code;
    };
    if (!args.empty() && args[0] == "--") args.erase(args.begin());
    if (!args.empty() && args[0].starts_with('-')) {
        const std::string message = args[0] == "-h" || args[0] == "--help"
                                        ? "flag: help requested"
                                        : "flag provided but not defined: " + args[0];
        if (args[0] != "-h" && args[0] != "--help") std::fputs((message + "\n").c_str(), stderr);
        std::fputs("Usage of agent:\n", stderr);
        return fail(message, 2);
    }
    if (args.empty()) return fail("usage: agent sync | status | ls [-json] | explain KEY | undelete [PATH...]", 2);
    if (args[0] == "explain" && args.size() > 1 && !oid(args[1]) && !request_id(args[1])) {
        auto resolved = git_in_dir("", {"rev-parse", "--verify", args[1] + "^{commit}"});
        if (!resolved) {
            const std::string diagnostic = resolved.error().to_string();
            const std::size_t status = diagnostic.find(": exit status ");
            const std::size_t suffix = status == std::string::npos ? std::string::npos : diagnostic.find(": ", status + 1);
            if (suffix != std::string::npos) std::fputs((diagnostic.substr(suffix + 2) + "\n").c_str(), stderr);
            return fail("git rev-parse --verify " + args[1] + "^{commit}: exit status " +
                        diagnostic.substr(status + 14, diagnostic.find(':', status + 14) - (status + 14)), 128);
        }
        args[1] = *resolved;
    }
    auto gitdir = git_in_dir("", {"rev-parse", "--absolute-git-dir"});
    if (!gitdir) {
        const std::string diagnostic = gitdir.error().to_string();
        const std::size_t status = diagnostic.find(": exit status ");
        const std::size_t suffix = status == std::string::npos ? std::string::npos : diagnostic.find(": ", status + 1);
        if (suffix != std::string::npos) {
            std::fputs((diagnostic.substr(suffix + 2) + "\n").c_str(), stderr);
        }
    }
    const bool in_repo = static_cast<bool>(gitdir) && !gitdir->empty();
    control::Call call;
    call.program = control::Program::Workspaced;
    call.argv = args;
    const std::string socket = sysx::get_env(kAgentEnv);
    ::setenv("BUILD_SNAPSHOTTER_CONTROL", (socket.empty() ? std::string(kDefaultSocket) : socket).c_str(), 1);
    int pack = -1;
    if (needs_pack(args)) {
        if (in_repo) pack = pack_delivery(*gitdir, args, call.tips); else pack = empty_pack();
        if (pack < 0) return 1;
        call.extra_fds.push_back(pack);
    }
    const control::Outcome out = control::call(call);
    if (pack >= 0) ::close(pack);
    if (out.usage || !out.replied) return fail(out.error, out.usage ? 2 : 1);
    if (in_repo) {
        const std::string path = *gitdir + "/" + std::string(kHeadFile);
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            for (std::size_t i = 0; i < out.reply.folder_head.size(); ++i) {
                if (i != 0) (void)::write(fd, "\n", 1);
                const auto &head = out.reply.folder_head[i];
                (void)::write(fd, head.data(), head.size());
            }
            (void)::write(fd, "\n", 1);
            ::close(fd);
        }
    }
    return out.exit_code;
}

} // namespace ws::agent

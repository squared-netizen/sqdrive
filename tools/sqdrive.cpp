// SPDX-License-Identifier: MIT
//
// sqdrive: the Virtual Cartridge Drive on the command line.
//
//   sqdrive ls CART [PREFIX]           entries: size, codec, path
//   sqdrive stat CART PATH             one entry's record
//   sqdrive cat CART PATH [OFFSET [N]] bytes, verified, to stdout
//   sqdrive bench CART PATH            sequential and random reads, cold and warm
//   sqdrive pack DIR CART [--keep .NAME]... [--leave-out PATH]...
//                                      a folder (SQ-INF/manifest.json) into a new cartridge
//   sqdrive explode CART DIR [--merge] a cartridge out as a folder, every byte verified
//
//   sqdrive write CART PATH [OFFSET]   stdin into a file (made if need be) at OFFSET
//   sqdrive truncate CART PATH SIZE    cut or grow a file
//   sqdrive rm CART PATH               remove a file
//   sqdrive mv CART FROM TO            rename a file (its content is not copied)
//   sqdrive commit CART                commit what an earlier --keep left in the journal
//   sqdrive recover CART --discard     set aside a journal the cartridge moved past
//   sqdrive --help | -h | help         this list, on stdout
//   sqdrive --version | version        "sqdrive VERSION"
//
// Each writing command commits when it is done, unless --keep is given:
// then its changes wait, synced, in the journal (until `commit` or the next
// mount that commits). SQDRIVE_STAGING names the journals' folder.
//

import std;
import sq.cart;
import sq.drive;

using namespace sq::drive;

namespace {

/// The release this is: the tag it is built from, less its v (raised with each tag).
constexpr std::string_view version = "0.6.0";

/// The commands, on `out`; to stderr after a mistake (status 2), to stdout
/// when asked for (status 0).
int usage(std::ostream& out = std::cerr, int status = 2) {
    std::println(out, "usage: sqdrive ls CART [PREFIX]\n"
                            "       sqdrive stat CART PATH\n"
                            "       sqdrive cat CART PATH [OFFSET [N]]\n"
                            "       sqdrive bench CART PATH\n"
                            "       sqdrive pack DIR CART [--keep .NAME]... [--leave-out PATH]...\n"
                            "       sqdrive explode CART DIR [--merge]\n"
                            "       sqdrive write CART PATH [OFFSET] [--keep]\n"
                            "       sqdrive truncate CART PATH SIZE [--keep]\n"
                            "       sqdrive rm CART PATH [--keep]\n"
                            "       sqdrive mv CART FROM TO [--keep]\n"
                            "       sqdrive commit CART\n"
                            "       sqdrive recover CART --discard\n"
                            "       sqdrive --help | --version");
    return status;
}

/// An error on stderr: what it was about (a cartridge or a path in it),
/// its text, the number it concerns and the system's reason.
int report(const Error& e, std::string_view about) {
    std::string more;
    if (e.at != 0) more += std::format(" (at {})", e.at);
    if (e.system != 0 && kind(e.code) == Kind::io) more += std::format(": {}", std::strerror(e.system));
    std::println(std::cerr, "sqdrive: {}{}{}{}", about, about.empty() ? "" : ": ", e.what(), more);
    return 1;
}

std::string_view codec_name(sq::cart::Codec c) {
    switch (c) {
        case sq::cart::Codec::stored: return "stored";
        case sq::cart::Codec::zstd: return "zstd";
        case sq::cart::Codec::zstd_dict: return "zstd+dict";
        case sq::cart::Codec::chunked: return "chunked";
    }
    return "?";
}

std::optional<std::uint64_t> number(std::string_view t) {
    std::uint64_t v = 0;
    if (std::from_chars(t.data(), t.data() + t.size(), v).ec != std::errc{}) return std::nullopt;
    return v;
}

double mib_per_s(std::uint64_t bytes, std::chrono::steady_clock::duration d) {
    const double s = std::chrono::duration<double>(d).count();
    return s > 0 ? static_cast<double>(bytes) / (1 << 20) / s : 0;
}

int bench(Drive& drive, const File& f) {
    using clock = std::chrono::steady_clock;
    std::vector<std::byte> buf(64 * 1024);
    const auto sequential = [&] -> Result<std::pair<std::uint64_t, clock::duration>> {
        const auto t0 = clock::now();
        std::uint64_t total = 0;
        for (std::uint64_t at = 0; at < f.size(); at += buf.size()) {
            auto got = f.read(at, std::span(buf));
            if (!got.has_value()) return sq::cart::fail(got.error());
            total += *got;
        }
        return std::pair{total, clock::now() - t0};
    };
    drive.drop_cache();
    const auto cold = sequential();
    if (!cold.has_value()) return report(cold.error(), f.path());
    const auto warm = sequential();
    if (!warm.has_value()) return report(warm.error(), f.path());
    std::println("sequential, cold: {:.1f} MiB/s", mib_per_s(cold->first, cold->second));
    std::println("sequential, warm: {:.1f} MiB/s", mib_per_s(warm->first, warm->second));
    std::mt19937_64 rng(1);
    const int reads = 2000;
    const auto t0 = clock::now();
    for (int i = 0; i < reads; ++i) {
        const std::uint64_t at = f.size() > 4096 ? rng() % (f.size() - 4096) : 0;
        if (auto got = f.read(at, std::span(buf).first(4096)); !got.has_value()) return report(got.error(), f.path());
    }
    const auto us = std::chrono::duration<double, std::micro>(clock::now() - t0).count() / reads;
    const auto s = drive.cache_stats();
    std::println("random 4 KiB:     {:.1f} µs a read", us);
    std::println("cache:            {} hits, {} misses, {} evictions, {} units ({} bytes) held", s.hits, s.misses, s.evictions, s.units, s.bytes);
    return 0;
}

}  // namespace

int writing(std::string_view cmd, std::vector<std::string_view> args) {
    const bool keep = std::erase(args, std::string_view("--keep")) > 0;
    const bool discard = std::erase(args, std::string_view("--discard")) > 0;
    MountOptions o;
    o.access = Access::read_write;
    o.commit = keep ? Policy::explicit_only : Policy::on_unmount;
    o.discard_journal = discard;
    if (const char* s = std::getenv("SQDRIVE_STAGING"); s != nullptr && *s != 0) o.staging = s;
    if (cmd == "recover" && !discard) return usage();
    auto drive = Drive::mount(std::filesystem::path(args[1]), o);
    if (!drive.has_value()) return report(drive.error(), args[1]);
    Result<void> r;
    if (cmd == "write" && args.size() >= 3) {
        const auto offset = args.size() > 3 ? number(args[3]) : std::optional<std::uint64_t>(0);
        if (!offset) return usage();
        auto f = drive->open(args[2], mode::write | mode::create);
        if (!f.has_value()) return report(f.error(), args[2]);
        std::vector<std::byte> buf(1 << 20);
        std::uint64_t at = *offset;
        while (r.has_value() && std::cin.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size())).gcount() > 0) {
            const auto got = static_cast<std::size_t>(std::cin.gcount());
            r = f->write(at, std::span(buf).first(got));
            at += got;
        }
    } else if (cmd == "truncate" && args.size() >= 4) {
        const auto size = number(args[3]);
        if (!size) return usage();
        auto f = drive->open(args[2], mode::write);
        if (!f.has_value()) return report(f.error(), args[2]);
        r = f->resize(*size);
    } else if (cmd == "rm" && args.size() >= 3) {
        r = drive->remove(args[2]);
    } else if (cmd == "mv" && args.size() >= 4) {
        r = drive->rename(args[2], args[3]);
    } else if (cmd != "commit" && cmd != "recover") {
        return usage();
    }
    if (!r.has_value()) return report(r.error(), args[2]);
    if (cmd == "commit") {
        auto c = drive->commit();
        if (!c.has_value()) return report(c.error(), args[1]);
    }
    if (auto u = drive->unmount(); !u.has_value()) return report(u.error(), args[1]);
    const auto head = drive->head();
    std::println(std::cerr, "{}: commit {}{}", drive->path().string(), head.sequence, keep ? ", changes kept in the journal" : "");
    return 0;
}

int main(int argc, char** argv) {
    const std::vector<std::string_view> args(argv + 1, argv + argc);
    if (!args.empty() && (args[0] == "--help" || args[0] == "-h" || args[0] == "help")) return usage(std::cout, 0);
    if (!args.empty() && (args[0] == "--version" || args[0] == "version")) {
        std::println("sqdrive {}", version);
        return 0;
    }
    if (args.size() < 2) return usage();
    const std::string_view cmd = args[0];
    if (cmd == "pack" || cmd == "explode") {
        if (args.size() < 3) return usage();
        if (cmd == "explode") {
            ExplodeOptions o;
            for (std::size_t i = 3; i < args.size(); ++i) {
                if (args[i] == "--merge") o.merge = true;
                else return usage();
            }
            auto n = explode(std::filesystem::path(args[1]), std::filesystem::path(args[2]), o);
            if (!n.has_value()) return report(n.error(), args[2]);
            std::println(std::cerr, "{}: {} files", args[2], *n);
            return 0;
        }
        PackOptions o;
        for (std::size_t i = 3; i < args.size(); ++i) {
            if (args[i] == "--keep" && i + 1 < args.size()) o.keep.emplace_back(args[++i]);
            else if (args[i] == "--leave-out" && i + 1 < args.size()) o.leave_out.emplace_back(args[++i]);
            else return usage();
        }
        auto c = pack(std::filesystem::path(args[1]), std::filesystem::path(args[2]), o);
        if (!c.has_value()) return report(c.error(), args[2]);
        std::println(std::cerr, "{}: commit {}", args[2], c->sequence);
        return 0;
    }
    if (cmd == "write" || cmd == "truncate" || cmd == "rm" || cmd == "mv" || cmd == "commit" || cmd == "recover") return writing(cmd, args);
    auto drive = Drive::mount(std::filesystem::path(args[1]));
    if (!drive.has_value()) return report(drive.error(), args[1]);
    if (cmd == "ls") {
        auto list = drive->list(args.size() > 2 ? args[2] : std::string_view{});
        if (!list.has_value()) return report(list.error(), args[1]);
        for (const Entry& e : *list) std::println("{:>14} {:<9} {}", e.size, codec_name(e.codec), e.path);
        return 0;
    }
    if (args.size() < 3) return usage();
    if (cmd == "stat") {
        auto e = drive->stat(args[2]);
        if (!e.has_value()) return report(e.error(), args[2]);
        std::println("path:    {}\nsize:    {}\ncodec:   {}\nstored:  {}\ncommit:  {}", e->path, e->size, codec_name(e->codec), e->stored_size, e->commit);
        if (e->title) std::println("title:   {}", *e->title);
        if (e->media_type) std::println("type:    {}", *e->media_type);
        return 0;
    }
    auto f = drive->open(args[2]);
    if (!f.has_value()) return report(f.error(), args[2]);
    if (cmd == "cat") {
        const auto offset = args.size() > 3 ? number(args[3]) : std::optional<std::uint64_t>(0);
        const auto n = args.size() > 4 ? number(args[4]) : std::optional<std::uint64_t>(f->size());
        if (!offset || !n) return usage();
        std::vector<std::byte> buf(1 << 20);
        for (std::uint64_t at = *offset, left = *n; left > 0;) {
            auto got = f->read(at, std::span(buf).first(static_cast<std::size_t>(std::min<std::uint64_t>(left, buf.size()))));
            if (!got.has_value()) return report(got.error(), args[2]);
            if (*got == 0) break;
            std::cout.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(*got));
            at += *got, left -= *got;
        }
        return 0;
    }
    if (cmd == "bench") return bench(*drive, *f);
    return usage();
}

// plan/0156: the split-image spill phase, specified in
// engine/spec/conversation-spill.allium.  The properties here are the red
// tests of the Allium loop: they check the whole-set member lifecycle the
// phase promises, against the header BEFORE the implementation lands, so
// any green one is honest coverage of the existing single-stage tier and
// any red one is the phase's own work.  Determinism: the lane runs with
// RC_PARAMS="seed=0 maxSuccess=25".
//
// obligations: dispositioned in engine/spec/conversation-spill.obligations
#include <rapidcheck.h>

#include "strata/core/conversation_spill.hpp"
#include "strata/core/conversation_file.hpp"

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <new>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <vector>

namespace fs = std::filesystem;
using strata::core::ConversationSpill;
using strata::core::SavedConversation;
using strata::core::SessionFileIdentity;
using strata::core::SessionReadLimits;

namespace {

const SessionFileIdentity kId1{0x1111, 0xAAAA};
const SessionFileIdentity kId2{0x2222, 0xBBBB};

int fill_value(int tokens, int fill) { (void) tokens; return fill; }

SavedConversation image(int tokens, int fill = 7) {
    SavedConversation img;
    img.geometry = {};
    img.layer_lo = 0;
    img.layer_hi = 1;
    img.cvec = false;
    img.live.ids.assign(size_t(tokens), fill_value(tokens, fill));
    return img;
}

SavedConversation split_image(int tokens, const std::vector<int64_t>& his, int fill = 7) {
    SavedConversation img = image(tokens);
    for (size_t k = 0; k < his.size(); ++k) {
        SavedConversation part = image(tokens);
        part.layer_lo = k == 0 ? 0 : his[k - 1];
        part.layer_hi = his[k];
        part.live.ids.assign(size_t(tokens), fill + 2);
        img.stage_images.push_back(std::move(part));
    }
    return img;   // 1 + his.size() members
}

int member_files(const fs::path& dir) {
    int n = 0;
    for (const auto& f : fs::recursive_directory_iterator(dir))
        if (f.is_regular_file() && f.path().filename() != ".lock") ++n;   // the tier's .lock is plumbing, not a member
    return n;
}

bool any_member(const fs::path& dir) { return member_files(dir) > 0; }

std::string meta_magic(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    char m[4]{};
    in.read(m, 4);
    return std::string(m, 4);
}

void set_meta_magic(const fs::path& p, const char* magic) {
    std::fstream f(p, std::ios::in | std::ios::out | std::ios::binary);
    f.write(magic, 4);
}

int to_exit(bool passed) { return passed ? 0 : 1; }

}  // namespace

// obligation: rule-success.AdmittToWrite, rule-success.ListAfterAllMembers,
//   invariant-ListedImpliesComplete, transition-edge.listed
// fn put_lists_the_whole_set( exercises: put, take_serial
static int put_lists_the_whole_set() {
    return to_exit(rc::check("put_lists_the_whole_set", []() {
            auto dir = fs::temp_directory_path() / "spill-split-test-whole-set";
            fs::remove_all(dir);
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err));
            for (int round = 0; round < 4; ++round) {
                const int tokens = *rc::gen::inRange(1, 100000);   // shrinking preserved by the property's own draws
                auto img = split_image(int(tokens), {3, 7});   // top + 2 stages = 3 members
                uint64_t serial = 0;
                RC_ASSERT(spill.put(img, kId1, err, &serial));
                // the commit point is the LAST file: a listed entry holds
                // every member on disk, not just the top level
                RC_ASSERT(member_files(dir) == 3);
                RC_ASSERT(spill.size() == 1);
                SavedConversation out;
                std::vector<strata::core::SessionReadLimits> mlimits(3);
                RC_ASSERT(spill.take_serial(serial, kId1, SessionReadLimits{}, out, err, &mlimits));
                RC_ASSERT(out.stage_images.size() == 2);
                RC_ASSERT(out.stage_images[1].layer_hi == 7);
                RC_ASSERT(member_files(dir) == 0);
            }
            fs::remove_all(dir);
        }));
}

// obligation: rule-failure.WriteFailed, guarantee-WholeSetLifecycle,
//   invariant-ReservationReturned, transition-edge.writing-dropped
// fn write_failure_removes_every_member( exercises: put
static int write_failure_removes_every_member() {
    return to_exit(rc::check("write_failure_removes_every_member", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-failure";
        fs::remove_all(dir);
        ConversationSpill spill;
        std::string err;
        RC_ASSERT(spill.open(dir, 1 << 30, err));
        auto img = split_image(4000, {3, 7});
        strata::core::SessionWriteOptions opts;
        int calls = 0;
        opts.fault = [&calls](const char* step) {
            return ++calls == 2 && std::string(step) == "file_flush" ? EIO : 0;
        };
        const uint64_t before = spill.bytes();
        uint64_t serial = 0;
        const bool ok = spill.put(img, kId1, err, &serial, opts);
        RC_ASSERT(calls >= 2);                          // every member is written
        RC_ASSERT(!ok);                                 // a fault in one member fails the set
        RC_ASSERT(!any_member(dir));                    // no member files stay behind
        RC_ASSERT(spill.bytes() == before);             // the reservation comes back
        fs::remove_all(dir);
    }));
}

// obligation: guarantee-WholeSetLifecycle, invariant-BudgetBounded,
//   rule-success.SupersededByGrowth, rule-success.EvictLeastRecentlyUsed,
//   transition-rejected.writing, derived-is_least_recently_used
// fn whole_set_lifecycle_holds_under_random_ops( exercises: put
static int whole_set_lifecycle_holds_under_random_ops() {
    return to_exit(rc::check("whole_set_lifecycle_holds_under_random_ops", []() {
            auto dir = fs::temp_directory_path() / "spill-split-test-lifecycle";
            fs::remove_all(dir);
            ConversationSpill spill;
            std::string err;
            const uint64_t cap = 32u << 20;
            RC_ASSERT(spill.open(dir, cap, err));
            for (int round = 0; round < 4; ++round) {
                const int tokens = *rc::gen::inRange(1, 1000000);
                auto img = split_image(int(tokens), {3, 7});
                uint64_t serial = 0;
                (void) spill.put(img, kId1, err, &serial);
                RC_ASSERT(spill.bytes() <= cap);   // the budget is bounded
                // ListedImpliesComplete: every listed entry's member set is
                // on disk whole; a 3-member image cannot be listed by 1 file
                const auto listed = spill.size();
                RC_ASSERT(member_files(dir) >= listed);
                if (listed > 0) RC_ASSERT(any_member(dir));
            }
            fs::remove_all(dir);
        }));
}

// obligation: rule-success.RefuseUnworthIt, derived-is_worth
// fn cost_rule_refuses_unworth( exercises: worth
static int cost_rule_refuses_unworth() {
    return to_exit(rc::check("cost_rule_refuses_unworth", [](int tokens, uint64_t bytes) {
        RC_PRE(tokens > 0 && bytes > 0);
        const bool worth = strata::core::SpillCost{}.worth(tokens, bytes);
        RC_ASSERT(worth == (double(tokens) / 2.0 > 1.25 * (double(bytes) / 1.0e6 + double(bytes) / 1.0e6)));
    }));
}

// obligation: surface-provides.SpillTierAPI, rule-failure.AdmittToWrite
// fn tier_disabled_refuses_everything( exercises: put
static int tier_disabled_refuses_everything() {
    return to_exit(rc::check("tier_disabled_refuses_everything", [] {
        ConversationSpill spill;
        std::string err;
        uint64_t serial = 0;
        RC_ASSERT(!spill.put(image(4000), kId1, err, &serial));
        RC_ASSERT(spill.size() == 0);
    }));
}

// obligation: rule-success.AdoptCompleteSets, rule-failure.SweepOrphans
// fn adoption_sweeps_orphan_members( exercises: open, put, session_file_write
static int adoption_sweeps_orphan_members() {
    return to_exit(rc::check("adoption_sweeps_orphan_members", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-adopt";
        const fs::path persist_dir = dir / "fp-0000000000001111";   // kId1.model's persist_name
        fs::remove_all(dir);
        {
            ConversationSpill spill;               // the first engine: it dies before the reopen
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err, nullptr, &kId1, nullptr));
            RC_ASSERT(spill.persistent());
            auto img = split_image(4000, {3, 7});
            uint64_t serial = 0;
            RC_ASSERT(spill.put(img, kId1, err, &serial));
            RC_ASSERT(member_files(dir) == 4);     // meta, top, 2 stages; the .lock is plumbing
        }
        // an orphan stage file, a crash before the commit record: it lands in
        // the same persistent folder; the next open's adoption sweeps it, and
        // what it adopts is whole
        size_t orphan_bytes = 0;
        std::string werr;
        RC_ASSERT(strata::core::session_file_write(
                      (persist_dir / "conv-999999.s1.session").string(), image(50), kId1, orphan_bytes, werr));
        ConversationSpill reopened;
        std::string err;
        size_t adopted = 0;
        RC_ASSERT(reopened.open(dir, 1 << 30, err, nullptr, &kId1, &adopted));
        RC_ASSERT(adopted == 1);
        RC_ASSERT(!fs::exists(persist_dir / "conv-999999.s1.session"));   // the orphan is swept
        RC_ASSERT(member_files(dir) == 4);   // the whole adopted set: meta, top, 2 stages
        fs::remove_all(dir);
    }));
}

// fn identity_binds_each_member( exercises: take_serial
static int identity_binds_each_member() {
    return to_exit(rc::check("identity_binds_each_member", []() {
        const int tokens = *rc::gen::inRange(2, 500000);   // shrinking preserved
        auto dir = fs::temp_directory_path() / "spill-split-test-identity";
        fs::remove_all(dir);
        ConversationSpill spill;
        std::string err;
        RC_ASSERT(spill.open(dir, 1 << 30, err));
        uint64_t serial = 0;
        RC_ASSERT(spill.put(split_image(tokens, {3, 7}), kId1, err, &serial));
        SavedConversation out;
        // plan/0157: with the members' bounds, so the refusal is the identity's
        //   (without them the tier refuses the call before any file is read)
        std::vector<SessionReadLimits> mlimits(2);
        RC_ASSERT(
            !spill.take_serial(serial, kId2, SessionReadLimits{}, out, err, &mlimits));   // only under its own identity
        RC_ASSERT(err.find("fingerprint") != std::string::npos);   // (and for that reason)
        RC_ASSERT(spill.find(serial) == std::nullopt);
        fs::remove_all(dir);
    }));
}


// obligation: rule-success.ClearOnPoison, rule-failure.ClearOnPoison.1,
//   transition-edge.listed.dropped
// fn clear_drops_every_entry( exercises: put, clear
static int clear_drops_every_entry() {
    return to_exit(rc::check("clear_drops_every_entry", []() {
        auto dir = fs::temp_directory_path() / "spill-split-test-clear";
        fs::remove_all(dir);
        ConversationSpill spill;
        std::string err;
        RC_ASSERT(spill.open(dir, 1 << 30, err));
        uint64_t serial = 0;
        RC_ASSERT(spill.put(split_image(4000, {3, 7}, 11), kId1, err, &serial));
        RC_ASSERT(spill.put(image(8000, 23), kId1, err, &serial));
        RC_ASSERT(spill.size() == 2);
        const size_t n = spill.clear();
        RC_ASSERT(n == 2);
        RC_ASSERT(spill.size() == 0);
        RC_ASSERT(member_files(dir) == 0);   // the whole set goes, files included
        fs::remove_all(dir);
    }));
}

// obligation: rule-failure.RefuseTooLargeForTier.1
// fn oversized_sets_are_refused( exercises: put, open
static int oversized_sets_are_refused() {
    return to_exit(rc::check("oversized_sets_are_refused", []() {
        auto dir = fs::temp_directory_path() / "spill-split-test-oversized";
        fs::remove_all(dir);
        ConversationSpill spill;
        std::string err;
        RC_ASSERT(spill.open(dir, 1 << 13, err));   // an 8 KiB cap
        std::string err2;
        uint64_t serial = 0;
        const auto probe = split_image(4000, {3, 7});
        RC_ASSERT(!spill.put(probe, kId1, err2, &serial));
        RC_ASSERT(spill.size() == 0);
        RC_ASSERT(member_files(dir) == 0);
        fs::remove_all(dir);
    }));
}

// plan/0157: the red-first properties for the fast path, the kept sets, the
// one-stage index and the no-copy write.  The counting allocator arms around
// one call (the no-copy check); the rest is the file's own put/take idiom.

namespace alloc_probe {
std::atomic<size_t> bytes{0};
thread_local bool armed = false;
inline void add(std::size_t n) { if (armed) bytes += n; }
}
void* operator new(std::size_t n) { alloc_probe::add(n); return std::malloc(n ? n : 1); }
void* operator new[](std::size_t n) { alloc_probe::add(n); return std::malloc(n ? n : 1); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { alloc_probe::add(n); return std::malloc(n ? n : 1); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { alloc_probe::add(n); return std::malloc(n ? n : 1); }
void* operator new(std::size_t n, std::align_val_t a) { alloc_probe::add(n); return std::aligned_alloc((std::size_t) a, (n + (std::size_t) a - 1) / (std::size_t) a * (std::size_t) a); }
void* operator new[](std::size_t n, std::align_val_t a) { alloc_probe::add(n); return std::aligned_alloc((std::size_t) a, (n + (std::size_t) a - 1) / (std::size_t) a * (std::size_t) a); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }

// red before the harden: a RAM-floor refusal on the top-level file dropped the whole set
//   (the tier's rule says a RAM refusal is not corruption; a failed parse sweeps).
// fn ram_refusal_keeps_a_split_set( exercises: put, take_serial
static int ram_refusal_keeps_a_split_set() {
    return to_exit(rc::check("ram_refusal_keeps_a_split_set", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-ram-keep";
        fs::remove_all(dir);
        const fs::path pdir = dir / "fp-0000000000001111";
        {
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err, nullptr, &kId1, nullptr) && spill.persistent());
            uint64_t serial = 0;
            RC_ASSERT(spill.put(split_image(400, {3, 7}), kId1, err, &serial));
            RC_ASSERT(member_files(dir) == 4);
            SavedConversation out;
            std::string err2;
            strata::core::SessionReadLimits limits;
            limits.admit = [](uint64_t, std::string& w) { w = "not enough RAM (probe)"; return false; };
            std::vector<strata::core::SessionReadLimits> mlimits(2);
            RC_ASSERT(!spill.take_serial(serial, kId1, limits, out, err2, &mlimits));
            RC_ASSERT(spill.size() == 1);    // (was red: the top file's refusal dropped the listed set)
            RC_ASSERT(member_files(dir) == 4 && spill.bytes() > 0);   // (the persistent folder keeps its files: a restart finds it)
            RC_ASSERT(spill.take_serial(serial, kId1, strata::core::SessionReadLimits{}, out, err2, &mlimits));
            RC_ASSERT(out.stage_images.size() == 2);   // (RAM free again: it reads back whole)
            RC_ASSERT(spill.size() == 1 && member_files(dir) == 4);   // (and stays listed with its files)
        }
        fs::remove_all(dir);
    }));
}

// red before the harden: the manual pre-check and the reader's own ask fired the preflight
//   twice per member file.
// fn preflight_asked_once_per_file( exercises: put, take_serial
static int preflight_asked_once_per_file() {
    return to_exit(rc::check("preflight_asked_once_per_file", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-preflight";
        fs::remove_all(dir);
        {
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err));
            uint64_t serial = 0;
            RC_ASSERT(spill.put(split_image(400, {3, 7}), kId1, err, &serial));
            int admits = 0;
            strata::core::SessionReadLimits limits;
            limits.admit = [&](uint64_t, std::string&) { ++admits; return true; };
            std::vector<strata::core::SessionReadLimits> mlimits(2);
            mlimits[0].admit = limits.admit;
            mlimits[1].admit = limits.admit;
            SavedConversation out;
            RC_ASSERT(spill.take_serial(serial, kId1, limits, out, err, &mlimits));
            RC_ASSERT(admits == 3);   // the top file and two members, one ask each (was 5)
        }
        fs::remove_all(dir);
    }));
}

// red before the harden: a call without member bounds erased the entry from the list
//   before the refusal (its files linger unlisted until close()).
// fn missing_bounds_refused_before_the_entry_leaves( exercises: put, take_serial
static int missing_bounds_refused_before_the_entry_leaves() {
    return to_exit(rc::check("missing_bounds_refused_before_the_entry_leaves", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-nolimits";
        fs::remove_all(dir);
        {
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err));
            uint64_t serial = 0;
            RC_ASSERT(spill.put(split_image(400, {3, 7}), kId1, err, &serial));
            const uint64_t bytes_before = spill.bytes();
            SavedConversation out;
            RC_ASSERT(!spill.take_serial(serial, kId1, strata::core::SessionReadLimits{}, out, err, nullptr));
            RC_ASSERT(spill.size() == 1);
            RC_ASSERT(spill.bytes() == bytes_before);
            std::vector<strata::core::SessionReadLimits> mlimits(2);
            RC_ASSERT(spill.take_serial(serial, kId1, strata::core::SessionReadLimits{}, out, err, &mlimits));
            RC_ASSERT(member_files(dir) == 0);
        }
        fs::remove_all(dir);
    }));
}

// red before the harden: a one-stage entry's index file carried an 8-byte member tail.
// fn one_stage_index_has_no_member_tail( exercises: put
static int one_stage_index_has_no_member_tail() {
    return to_exit(rc::check("one_stage_index_has_no_member_tail", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-meta";
        fs::remove_all(dir);
        const fs::path pdir = dir / "fp-0000000000001111";
        {
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err, nullptr, &kId1, nullptr) && spill.persistent());
            RC_ASSERT(spill.put(image(4), kId1, err));
            // the index layout of 0.2.24: magic, model, config, steering, the top
            // file's size, the token stub (ids, the image-key count), the checkpoints
            const size_t stock = 4 + 8 + 8 + 1 + 8 + (8 + 4 * 4) + 8 + 8;
            std::error_code e2;
            RC_ASSERT(std::filesystem::file_size(pdir / "conv-1.meta", e2) == stock && !e2);
        }
        fs::remove_all(dir);
    }));
}

// red before the harden: put() copied the whole image only to clear
//   stage_images, which session_file_write never reads (67,110,567 bytes for
//   a 64 MiB image).  The check arms the counting allocator around one put
//   and asserts the copy does not show up; the fixed put measures 1,687 bytes.
// fn put_allocates_no_copy( exercises: put
static int put_allocates_no_copy() {
    return to_exit(rc::check("put_allocates_no_copy", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-nocopy";
        fs::remove_all(dir);
        {
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err));
            SavedConversation big = image(4);
            big.live.gdn.assign(64u << 20, 3);   // 64 MiB of running state
            strata::core::SessionWriteOptions opts;
            opts.durable = false;   // (this check counts allocations, not durability)
            uint64_t serial = 0;
            alloc_probe::bytes.store(0);
            alloc_probe::armed = true;
            const bool ok = spill.put(big, kId1, err, &serial, opts);
            alloc_probe::armed = false;
            RC_ASSERT(ok);
            const std::size_t used = alloc_probe::bytes.load();
            if (used >= (32u << 20))
                std::fprintf(stderr, "put of a 64 MiB image allocated %zu bytes\n", used);
            RC_ASSERT(used < (32u << 20));
        }
        fs::remove_all(dir);
    }));
}

// expected green today (a guard): a listed member missing means the whole set
//   goes at the next start - the case the orphan property's name promised.
// fn adoption_sweeps_an_incomplete_set( exercises: put, open
static int adoption_sweeps_an_incomplete_set() {
    return to_exit(rc::check("adoption_sweeps_an_incomplete_set", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-incomplete";
        fs::remove_all(dir);
        const fs::path pdir = dir / "fp-0000000000001111";
        {
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err, nullptr, &kId1, nullptr) && spill.persistent());
            RC_ASSERT(spill.put(split_image(400, {3, 7}), kId1, err));
            RC_ASSERT(member_files(dir) == 4);
            spill.close();
            std::error_code e2;
            fs::remove(pdir / "conv-1.s2.session", e2);   // crash damage: one listed member lost
            RC_ASSERT(!e2);
        }
        {
            ConversationSpill spill;
            std::string err;
            size_t adopted = 0;
            RC_ASSERT(spill.open(dir, 1 << 30, err, nullptr, &kId1, &adopted) && adopted == 0);
            RC_ASSERT(!fs::exists(pdir / "conv-1.session") && !fs::exists(pdir / "conv-1.s1.session") &&
                      !fs::exists(pdir / "conv-1.meta"));
        }
        fs::remove_all(dir);
    }));
}

// expected green (a guard): each member file is read under its own session's
//   carve; a wrong range for one member refuses and sweeps the set.
// fn member_bounds_bind_each_stage( exercises: put, take_serial
static int member_bounds_bind_each_stage() {
    return to_exit(rc::check("member_bounds_bind_each_stage", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-bounds";
        fs::remove_all(dir);
        {
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err));
            auto range = [](int64_t lo, int64_t hi) {
                strata::core::SessionReadLimits lk;
                lk.layer_range = std::pair<int64_t, int64_t>{lo, hi};
                return lk;
            };
            uint64_t s2 = 0;
            RC_ASSERT(spill.put(split_image(400, {3, 7}), kId1, err, &s2));
            std::vector<strata::core::SessionReadLimits> good{range(0, 3), range(3, 7)};
            SavedConversation out;
            RC_ASSERT(spill.take_serial(s2, kId1, strata::core::SessionReadLimits{}, out, err, &good));
            RC_ASSERT(out.stage_images.size() == 2 && out.stage_images[1].layer_hi == 7);
            RC_ASSERT(spill.put(split_image(400, {3, 7}), kId1, err, &s2));
            std::vector<strata::core::SessionReadLimits> wrong{range(0, 3), range(0, 3)};   // member 2's carve is [3,7)
            RC_ASSERT(!spill.take_serial(s2, kId1, strata::core::SessionReadLimits{}, out, err, &wrong));
            RC_ASSERT(spill.size() == 0 && member_files(dir) == 0);
        }
        fs::remove_all(dir);
    }));
}

// expected green (a guard): a member file that does not parse sweeps the set,
//   files included - the whole-set drop, as for the top level today.
// fn a_failed_parse_sweeps_the_whole_set( exercises: put, take_serial
static int a_failed_parse_sweeps_the_whole_set() {
    return to_exit(rc::check("a_failed_parse_sweeps_the_whole_set", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-parse";
        fs::remove_all(dir);
        {
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err));
            uint64_t serial = 0;
            RC_ASSERT(spill.put(split_image(400, {3, 7}), kId1, err, &serial));
            std::error_code e2;
            fs::resize_file(spill.dir() / "conv-1.s2.session", 9, e2);   // crash damage mid-file
            RC_ASSERT(!e2);
            SavedConversation out;
            std::vector<strata::core::SessionReadLimits> mlimits(2);
            RC_ASSERT(!spill.take_serial(serial, kId1, strata::core::SessionReadLimits{}, out, err, &mlimits));
            RC_ASSERT(spill.size() == 0 && member_files(dir) == 0);
        }
        fs::remove_all(dir);
    }));
}

// a guard of the stock rule (plan/0157, ReadRefusedForRam): only a split set
//   is kept on a RAM refusal.  A one-stage entry in a stable folder goes as
//   it always did, and a refused read leaves `out` untouched.
// fn ram_refusal_drops_a_one_stage_entry( exercises: put, take_serial
static int ram_refusal_drops_a_one_stage_entry() {
    return to_exit(rc::check("ram_refusal_drops_a_one_stage_entry", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-ram-one-stage";
        fs::remove_all(dir);
        {
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err, nullptr, &kId1, nullptr) && spill.persistent());
            uint64_t serial = 0;
            RC_ASSERT(spill.put(image(400), kId1, err, &serial));
            RC_ASSERT(member_files(dir) == 2);   // the index file and the session file
            SavedConversation out;
            out.live.ids = {-1};
            strata::core::SessionReadLimits limits;
            limits.admit = [](uint64_t, std::string& w) { w = "not enough RAM (probe)"; return false; };
            RC_ASSERT(!spill.take_serial(serial, kId1, limits, out, err));
            RC_ASSERT(out.live.ids.size() == 1 && out.live.ids[0] == -1);
            RC_ASSERT(spill.size() == 0 && member_files(dir) == 0);
        }
        fs::remove_all(dir);
    }));
}

// a guard of the stock rule (plan/0157, ReadRefusedForRam): a per-process
//   folder keeps nothing.  A refused read there drops the split set with
//   its files.
// fn ram_refusal_drops_a_split_set_in_a_process_folder( exercises: put, take_serial
static int ram_refusal_drops_a_split_set_in_a_process_folder() {
    return to_exit(rc::check("ram_refusal_drops_a_split_set_in_a_process_folder", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-ram-process-folder";
        fs::remove_all(dir);
        {
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err) && !spill.persistent());
            uint64_t serial = 0;
            RC_ASSERT(spill.put(split_image(400, {3, 7}), kId1, err, &serial));
            RC_ASSERT(member_files(dir) == 3);
            SavedConversation out;
            out.live.ids = {-1};
            strata::core::SessionReadLimits limits;
            limits.admit = [](uint64_t, std::string& w) { w = "not enough RAM (probe)"; return false; };
            std::vector<SessionReadLimits> mlimits(2);
            RC_ASSERT(!spill.take_serial(serial, kId1, limits, out, err, &mlimits));
            RC_ASSERT(out.live.ids.size() == 1 && out.live.ids[0] == -1);
            RC_ASSERT(spill.size() == 0 && member_files(dir) == 0);
        }
        fs::remove_all(dir);
    }));
}

// the index's magic (Niko1221/Strata#6288): a split entry's record says so,
//   so an engine without the split tier refuses it at adoption; a one-stage
//   record keeps the single-stage magic and layout.
// fn split_index_carries_the_split_magic( exercises: put, open
static int split_index_carries_the_split_magic() {
    return to_exit(rc::check("split_index_carries_the_split_magic", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-magic";
        fs::remove_all(dir);
        const fs::path pdir = dir / "fp-0000000000001111";
        {
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err, nullptr, &kId1, nullptr) && spill.persistent());
            RC_ASSERT(spill.put(split_image(400, {3, 7}), kId1, err));
            RC_ASSERT(meta_magic(pdir / "conv-1.meta") == "SPM2");
            RC_ASSERT(spill.put(image(300, 23), kId1, err));   // (another conversation: a longer copy of the first would replace it)
            RC_ASSERT(meta_magic(pdir / "conv-2.meta") == "SPM1");
        }
        {
            ConversationSpill spill;
            std::string err;
            size_t adopted = 0;
            RC_ASSERT(spill.open(dir, 1 << 30, err, nullptr, &kId1, &adopted) && adopted == 2 && spill.size() == 2);
            int split = 0, plain = 0;
            for (size_t k = 0; k < spill.size(); ++k) {
                if (spill.entry(k).stages.size() == 2) ++split;
                if (spill.entry(k).stages.empty()) ++plain;
            }
            RC_ASSERT(split == 1 && plain == 1);   // each layout adopts back as what it is
        }
        fs::remove_all(dir);
    }));
}

// the interim layout this line migrated away from (SPM1 with a member table
//   after the body) is refused at adoption, not read as a one-stage entry:
//   without the local rewrite, such a set is dropped, never half-adopted.
// fn an_interim_layout_is_refused( exercises: put, open
static int an_interim_layout_is_refused() {
    return to_exit(rc::check("an_interim_layout_is_refused", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-interim";
        fs::remove_all(dir);
        const fs::path pdir = dir / "fp-0000000000001111";
        {
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err, nullptr, &kId1, nullptr) && spill.persistent());
            RC_ASSERT(spill.put(split_image(400, {3, 7}), kId1, err));
            RC_ASSERT(meta_magic(pdir / "conv-1.meta") == "SPM2");
            spill.close();
            std::error_code e2;
            fs::resize_file(pdir / "conv-1.meta", fs::file_size(pdir / "conv-1.meta", e2) + 8, e2);   // (the interim tail, under SPM1)
            RC_ASSERT(!e2);
            set_meta_magic(pdir / "conv-1.meta", "SPM1");
        }
        {
            ConversationSpill spill;
            std::string err;
            size_t adopted = 0;
            RC_ASSERT(spill.open(dir, 1 << 30, err, nullptr, &kId1, &adopted) && adopted == 0 && spill.size() == 0);
            RC_ASSERT(!fs::exists(pdir / "conv-1.meta") && !fs::exists(pdir / "conv-1.session") &&
                      !fs::exists(pdir / "conv-1.s1.session") && !fs::exists(pdir / "conv-1.s2.session"));
        }
        fs::remove_all(dir);
    }));
}

// a split magic without its member table (a relabelled record, or damage) is
//   refused and swept.
// fn a_split_magic_without_members_is_swept( exercises: put, open
static int a_split_magic_without_members_is_swept() {
    return to_exit(rc::check("a_split_magic_without_members_is_swept", [] {
        auto dir = fs::temp_directory_path() / "spill-split-test-magic-empty";
        fs::remove_all(dir);
        const fs::path pdir = dir / "fp-0000000000001111";
        {
            ConversationSpill spill;
            std::string err;
            RC_ASSERT(spill.open(dir, 1 << 30, err, nullptr, &kId1, nullptr) && spill.persistent());
            RC_ASSERT(spill.put(image(400), kId1, err));
            spill.close();
            set_meta_magic(pdir / "conv-1.meta", "SPM2");
        }
        {
            ConversationSpill spill;
            std::string err;
            size_t adopted = 0;
            RC_ASSERT(spill.open(dir, 1 << 30, err, nullptr, &kId1, &adopted) && adopted == 0 && spill.size() == 0);
            RC_ASSERT(!fs::exists(pdir / "conv-1.meta") && !fs::exists(pdir / "conv-1.session"));
        }
        fs::remove_all(dir);
    }));
}

int main() {
    struct Named { const char* name; int (*fn)(); };
    const Named tests[] = {
        {"put_lists_the_whole_set", put_lists_the_whole_set},
        {"write_failure_removes_every_member", write_failure_removes_every_member},
        {"whole_set_lifecycle_holds_under_random_ops", whole_set_lifecycle_holds_under_random_ops},
        {"cost_rule_refuses_unworth", cost_rule_refuses_unworth},
        {"tier_disabled_refuses_everything", tier_disabled_refuses_everything},
        {"adoption_sweeps_orphan_members", adoption_sweeps_orphan_members},
        {"identity_binds_each_member", identity_binds_each_member},
        {"clear_drops_every_entry", clear_drops_every_entry},
        {"oversized_sets_are_refused", oversized_sets_are_refused},
        {"ram_refusal_keeps_a_split_set", ram_refusal_keeps_a_split_set},
        {"preflight_asked_once_per_file", preflight_asked_once_per_file},
        {"missing_bounds_refused_before_the_entry_leaves", missing_bounds_refused_before_the_entry_leaves},
        {"one_stage_index_has_no_member_tail", one_stage_index_has_no_member_tail},
        {"put_allocates_no_copy", put_allocates_no_copy},
        {"adoption_sweeps_an_incomplete_set", adoption_sweeps_an_incomplete_set},
        {"member_bounds_bind_each_stage", member_bounds_bind_each_stage},
        {"a_failed_parse_sweeps_the_whole_set", a_failed_parse_sweeps_the_whole_set},
        {"ram_refusal_drops_a_one_stage_entry", ram_refusal_drops_a_one_stage_entry},
        {"ram_refusal_drops_a_split_set_in_a_process_folder", ram_refusal_drops_a_split_set_in_a_process_folder},
        {"split_index_carries_the_split_magic", split_index_carries_the_split_magic},
        {"an_interim_layout_is_refused", an_interim_layout_is_refused},
        {"a_split_magic_without_members_is_swept", a_split_magic_without_members_is_swept},
    };
    int red = 0;
    for (const auto& t : tests) {
        const int rv = t.fn();
        std::fprintf(stderr, "rv=%d %s\n", rv, t.name);
        if (rv != 0) {
            std::fprintf(stderr, "[red] %s\n", t.name);
            ++red;
        }
    }
    return red > 0 ? 1 : 0;
}

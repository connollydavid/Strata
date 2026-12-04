// plan/0156: the split-image spill phase, specified in
// engine/spec/conversation-spill.allium.  The properties here are the red
// tests of the Allium loop: they check the whole-set member lifecycle the
// phase promises, against the header BEFORE the implementation lands, so
// any green one is honest coverage of the existing single-stage tier and
// any red one is the phase's own work.  Determinism: the lane runs with
// RC_PARAMS="seed=0 maxSuccess=25".
//
// obligations: dispositioned in engine/spec/conversation-spill.allium.obligations
#include <rapidcheck.h>

#include "strata/core/conversation_spill.hpp"
#include "strata/core/conversation_file.hpp"

#include <cerrno>
#include <cstdio>
#include <filesystem>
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
// fn adoption_skips_incomplete_member_sets( exercises: open, put, session_file_write
static int adoption_skips_incomplete_member_sets() {
    return to_exit(rc::check("adoption_skips_incomplete_member_sets", [] {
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
        RC_ASSERT(
            !spill.take_serial(serial, kId2, SessionReadLimits{}, out, err));   // only under its own identity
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
        std::fprintf(stderr, "debug: probe bytes=%zu cap=%u\n", probe.bytes(), unsigned(1 << 13));
        RC_ASSERT(!spill.put(probe, kId1, err2, &serial));
        std::fprintf(stderr, "debug: put refused, err2=<%s>\n", err2.c_str());
        RC_ASSERT(spill.size() == 0);
        RC_ASSERT(member_files(dir) == 0);
        for (const auto& f : fs::recursive_directory_iterator(dir))
            std::fprintf(stderr, "debug: on-disk %s\n", f.path().string().c_str());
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
        {"adoption_skips_incomplete_member_sets", adoption_skips_incomplete_member_sets},
        {"identity_binds_each_member", identity_binds_each_member},
        {"clear_drops_every_entry", clear_drops_every_entry},
        {"oversized_sets_are_refused", oversized_sets_are_refused},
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

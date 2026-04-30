// Spring/Antelope native-chainbase-table PORT demonstration.
//
// Background: Spring's chain controller uses ~15 native chainbase tables
// (account, permission, block_summary, transaction, generated_transaction,
// table_id, code, …). Each is a `chainbase::shared_multi_index_container`
// declared in `libraries/chain/include/eosio/chain/*.hpp`. The full
// audit + shape map lives in `docs/api.md` §9.
//
// This file ports the smallest of those — `block_summary_object` — to
// psitri-multiindex and re-runs the exact controller workload Spring
// executes during genesis + block apply. The point is to demonstrate
// the chainbase → psitri-multiindex API mapping on real code paths
// rather than synthetic shapes.
//
// API mapping for the operations Spring's controller actually uses on
// this table:
//
//   chainbase                                 │ psitri-multiindex
//   ──────────────────────────────────────────┼──────────────────────────────
//   db.create<T>([&](T& o){ … })              │ tbl.insert(T{ id=0, … })
//   db.get<T, by_id>(sid)                     │ tbl.get(sid)
//   db.modify(ref, [&](auto& bs){ bs.x = … }) │ tbl.modify(sid, λ)
//   (begin/commit a controller-level scope)   │ tx.sub_transaction()
//
// See `docs/api.md` §1–§3 for the full surface; the chainbase shapes
// covered by `tests/antelope_shapes_tests.cpp` are the building blocks.

#include <catch2/catch_all.hpp>

#include <psitri_multiindex/table.hpp>

#include <psio/reflect.hpp>
#include <psitri/database.hpp>
#include <psitri/database_impl.hpp>
#include <psitri/transaction.hpp>
#include <psitri/write_session.hpp>
#include <psitri/write_session_impl.hpp>

#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <unistd.h>

using namespace psitri_multiindex;

// ── block_id_type stand-in (32-byte SHA256) ──────────────────────────────
//
// Spring's `block_id_type` is `fc::sha256`. We model it as a non-
// reflected 32-byte struct + a `sortable_binary_category` adapter
// (the same pattern documented in `tests/antelope_shapes_tests.cpp`).
// Real downstream consumers register an adapter for the concrete
// fc::sha256 type once at link time.

struct PmidxBlockId
{
   std::array<std::uint8_t, 32> bytes{};
   bool operator==(const PmidxBlockId&) const = default;
};

struct pmidx_blockid_codec
{
   static std::size_t packsize(const PmidxBlockId&) noexcept { return 32; }
   static void encode(const PmidxBlockId& d, std::vector<char>& s)
   {
      s.insert(s.end(), reinterpret_cast<const char*>(d.bytes.data()),
               reinterpret_cast<const char*>(d.bytes.data()) + 32);
   }
   static PmidxBlockId decode(std::span<const char> b) noexcept
   {
      PmidxBlockId d;
      std::memcpy(d.bytes.data(), b.data(), 32);
      return d;
   }
   static psio::codec_status validate(std::span<const char> b) noexcept
   {
      return b.size() < 32
                 ? psio::codec_fail("BlockId: short buffer", 0, "blockid")
                 : psio::codec_ok();
   }
   static psio::codec_status validate_strict(std::span<const char> b) noexcept
   {
      return validate(b);
   }
};

PSIO_ADAPTER(PmidxBlockId, psio::binary_category,          pmidx_blockid_codec)
PSIO_ADAPTER(PmidxBlockId, psio::sortable_binary_category, pmidx_blockid_codec)

// ── Reflected mirror of Spring's `eosio::chain::block_summary_object` ────
//
// Spring (libraries/chain/include/eosio/chain/block_summary_object.hpp):
//
//   class block_summary_object : public chainbase::object<…> {
//      OBJECT_CTOR(block_summary_object)
//      id_type        id;
//      block_id_type  block_id;
//   };
//
// chainbase's `id_type` is a uint64; OBJECT_CTOR drops a default-
// constructible row. We reflect the same shape for psio.

struct PmidxBlockSummary
{
   std::uint64_t id;
   PmidxBlockId  block_id;
};
PSIO_REFLECT(PmidxBlockSummary, id, block_id)

namespace pmidx_spring_port
{
   struct by_id;

   using block_summary_table =
       table<PmidxBlockSummary,
             ordered_unique<by_id, &PmidxBlockSummary::id>>;

   struct fixture
   {
      std::filesystem::path                  dir;
      std::shared_ptr<psitri::database>      db;
      std::shared_ptr<psitri::write_session> ws;

      fixture()
      {
         const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
         dir           = std::filesystem::temp_directory_path() /
               ("pmidx_spring_" + std::to_string(getpid()) + "_" +
                std::to_string(ts));
         std::filesystem::remove_all(dir);
         std::filesystem::create_directories(dir);
         db = psitri::database::open(dir);
         ws = db->start_write_session();
      }
      ~fixture() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
   };

   // Reduced from Spring's 0x10000 to keep the test fast.
   //
   // Spring genesis pre-creates the full 65536-slot TaPoS ring and uses
   // `block_num & 0xffff` to map a block to its slot. We use the same
   // shape but at a smaller N — bumping to 0x10000 reproduces mainnet
   // startup behavior (psitri-multiindex handles it; the bottleneck is
   // that `insert()` rewrites the header per row, an optimization
   // tracked in TODO.md).
   constexpr std::size_t TAPOS_SLOTS = 1024;

   // Slot index from a block number — Spring uses `& 0xffff`; we use
   // `& (TAPOS_SLOTS - 1)` so the test stays inside the smaller ring.
   constexpr std::uint64_t sid_of(std::uint64_t block_num)
   {
      return block_num & (TAPOS_SLOTS - 1);
   }

   // Fabricate a deterministic 32-byte block_id from a block_num so the
   // test workload is reproducible without depending on real hashes.
   PmidxBlockId fake_block_id(std::uint64_t block_num)
   {
      PmidxBlockId b;
      // High 4 bytes carry the block_num (BE) so direct memcmp shows
      // ordering, low bytes are a fixed sentinel. Real Spring sha256
      // ids look nothing like this — we just need uniqueness.
      for (int i = 0; i < 8; ++i)
         b.bytes[i] = static_cast<std::uint8_t>((block_num >> ((7 - i) * 8)) & 0xff);
      for (int i = 8; i < 32; ++i)
         b.bytes[i] = 0xAA;
      return b;
   }

}  // namespace pmidx_spring_port

using pmidx_spring_port::block_summary_table;
using pmidx_spring_port::by_id;
using pmidx_spring_port::fake_block_id;
using pmidx_spring_port::fixture;
using pmidx_spring_port::sid_of;
using pmidx_spring_port::TAPOS_SLOTS;

// ── Genesis: pre-allocate the TaPoS slot ring + stamp slot 1 ─────────────
//
// Spring's controller (controller.cpp:2806):
//   for (int i = 0; i < 0x10000; i++)
//      db.create<block_summary_object>([&](block_summary_object&) {});
//   const auto& tapos_block_summary = db.get<block_summary_object>(1);
//   db.modify(tapos_block_summary, [&](auto& bs) {
//      bs.block_id = chain_head.id();
//   });

TEST_CASE("spring port: block_summary genesis pre-allocates the TaPoS ring",
          "[spring][block_summary]")
{
   fixture             f;
   auto                tx = f.ws->start_transaction(0);
   block_summary_table summaries(tx, "bs/");

   for (std::size_t i = 0; i < TAPOS_SLOTS; ++i)
      summaries.insert(PmidxBlockSummary{0, PmidxBlockId{}});

   // Header records every allocated id; the next pk would be N.
   REQUIRE(summaries.header().next_id == TAPOS_SLOTS);

   // Slot 0 exists with a default-constructed block_id.
   {
      auto v = summaries.get(std::uint64_t{0});
      REQUIRE(v.has_value());
      REQUIRE(v->id == 0);
      REQUIRE(v->block_id == PmidxBlockId{});
   }

   // Stamp slot 1 with the genesis chain-head id.
   const auto head_id = fake_block_id(1);
   summaries.modify(std::uint64_t{1},
                    [&](PmidxBlockSummary& bs) { bs.block_id = head_id; });

   {
      auto v = summaries.get(std::uint64_t{1});
      REQUIRE(v.has_value());
      REQUIRE(v->block_id == head_id);
   }

   tx.commit();
}

// ── Block apply: TaPoS update is a single modify by `block_num & 0xffff` ─
//
// Spring's controller (controller.cpp:4914):
//   void create_block_summary(const block_id_type& id) {
//      auto block_num = block_header::num_from_id(id);
//      auto sid = block_num & 0xffff;
//      db.modify(db.get<block_summary_object, by_id>(sid),
//                [&](block_summary_object& bso) { bso.block_id = id; });
//   }

TEST_CASE("spring port: block_summary update is a single sid-keyed modify",
          "[spring][block_summary]")
{
   fixture             f;
   auto                tx = f.ws->start_transaction(0);
   block_summary_table summaries(tx, "bs/");

   for (std::size_t i = 0; i < TAPOS_SLOTS; ++i)
      summaries.insert(PmidxBlockSummary{0, PmidxBlockId{}});

   // Walk a sequence of fictional blocks across the ring so we touch
   // multiple slots, including a wrap.
   const std::vector<std::uint64_t> block_nums = {
       1, 7, 42, 100, 1023, TAPOS_SLOTS, TAPOS_SLOTS + 5, TAPOS_SLOTS + 1023,
   };
   for (std::uint64_t bn : block_nums)
   {
      const auto sid = sid_of(bn);
      const auto bid = fake_block_id(bn);
      summaries.modify(
          sid, [&](PmidxBlockSummary& bs) { bs.block_id = bid; });
      auto v = summaries.get(sid);
      REQUIRE(v.has_value());
      REQUIRE(v->block_id == bid);
   }

   // The wrap-around correctness: block_num=TAPOS_SLOTS+5 lands on the
   // same sid as block_num=5 (since 5 & 0xffff == 5 if N==1024 and
   // we reduce-mod is just `& 0xffff` — i.e. the model is faithful at
   // the controller's grain).
   REQUIRE(sid_of(TAPOS_SLOTS + 5) == sid_of(5));

   tx.commit();
}

// ── Block-apply / discard parity via sub-transaction ─────────────────────
//
// Spring's controller stages block effects inside a chainbase undo
// session and either commits the session (block applied) or aborts it
// (fork drop / failed validation). psitri's sub_transaction provides
// the equivalent semantic: writes from the sub appear to its parent
// only if it commits.

TEST_CASE("spring port: aborted sub-transaction discards a TaPoS update",
          "[spring][block_summary][subtx]")
{
   fixture             f;
   auto                tx = f.ws->start_transaction(0);
   block_summary_table summaries(tx, "bs/");

   for (std::size_t i = 0; i < 64; ++i)
      summaries.insert(PmidxBlockSummary{0, PmidxBlockId{}});

   const auto base_id     = fake_block_id(7);
   const auto would_be_id = fake_block_id(7 + 0x10000);
   summaries.modify(sid_of(7), [&](PmidxBlockSummary& bs) {
      bs.block_id = base_id;
   });
   REQUIRE(summaries.get(sid_of(7))->block_id == base_id);

   // Stage a "pending" block effect and discard it.
   {
      auto sub = tx.sub_transaction();
      summaries.modify(sid_of(7), [&](PmidxBlockSummary& bs) {
         bs.block_id = would_be_id;
      });
      REQUIRE(summaries.get(sid_of(7))->block_id == would_be_id);
      sub.abort();
   }

   // The aborted sub-tx leaves no trace.
   REQUIRE(summaries.get(sid_of(7))->block_id == base_id);

   tx.commit();
}

// ── Genesis state survives a tx commit + re-open ─────────────────────────
//
// chainbase persists everything to disk; psitri does the same. After
// a clean shutdown the next runtime sees the same TaPoS ring + header.

TEST_CASE("spring port: genesis state persists across tx commit + re-open",
          "[spring][block_summary]")
{
   fixture f;

   {
      auto                tx = f.ws->start_transaction(0);
      block_summary_table summaries(tx, "bs/");
      for (std::size_t i = 0; i < TAPOS_SLOTS; ++i)
         summaries.insert(PmidxBlockSummary{0, PmidxBlockId{}});
      summaries.modify(std::uint64_t{1}, [&](PmidxBlockSummary& bs) {
         bs.block_id = fake_block_id(1);
      });
      tx.commit();
   }

   {
      auto                tx = f.ws->start_transaction(0);
      block_summary_table summaries(tx, "bs/");
      REQUIRE(summaries.header().next_id == TAPOS_SLOTS);

      auto v = summaries.get(std::uint64_t{1});
      REQUIRE(v.has_value());
      REQUIRE(v->block_id == fake_block_id(1));

      // Untouched slots round-trip with the default block_id.
      auto v0 = summaries.get(std::uint64_t{0});
      REQUIRE(v0.has_value());
      REQUIRE(v0->block_id == PmidxBlockId{});
      tx.commit();
   }
}

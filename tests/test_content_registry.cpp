// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// ContentRegistryTests: the CONSOLIDATED CONTENT ARCHITECTURE's first
// acceptance battery (Engine/Asset/content_registry.h — the ONE
// content-resolution authority). No GPU, no window: hand-built paks
// + a hand-written .tapp drive the registry end to end.
//
// THE CONVERGENCE CONTRACT (the reason this class exists): one
// texture, three providers (base pak + mod pak + loose dev override)
// — the compiled ASSET ID and the SERIALIZED PATH must resolve to the
// SAME effective provider, whatever the precedence state is, and
// disabling a layer must reveal the next one beneath it without
// breaking either lookup form. Both byte lanes are covered (the lazy
// PAGER lane first, then the adopted BACKEND lane — same bytes).

#include <Engine/Asset/appmanifest.h>
#include <Engine/Asset/content_registry.h>
#include <Engine/Asset/pak.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const char* name) {
    ++g_checks;
    if (cond) {
        std::cout << "PASS " << name << "\n";
    } else {
        ++g_failures;
        std::cout << "FAIL " << name << "\n";
    }
}

namespace fs = std::filesystem;
namespace ta = tour;

// The one ktx payload per provider (distinguished by a trailing tag
// byte — the envelope carries whatever we hand it, the comparisons
// are byte-exact).
std::vector<uint8_t> Ktx(uint8_t tag) {
    std::vector<uint8_t> b = {0xAB, 'K', 'T', 'X', ' ', '2', '0', 0x0D, 0x0A, 1, 2, 3, 4, 5};
    b.push_back(tag);
    return b;
}

void WriteFile(const fs::path& p, const void* data, size_t size) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(static_cast<const char*>(data), std::streamsize(size));
}

void WritePak(const fs::path& p, std::vector<uint8_t> image) {
    WriteFile(p, image.data(), image.size());
}

const std::string kStone = "content/models/s/stone.png";
const std::string kBell = "content/audio/bell.wav";

} // namespace

int main() {
    const fs::path tmp = fs::temp_directory_path() / "tourmaline_cr";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    // ---- the content universe -----------------------------------------
    // base.pak: stone (BASE) + bell (the sound lane's proof).
    // mod.pak: stone (MOD) — the override pak.
    // dev tree: stone as a LOOSE file (DEV) — the loose override.
    // broken.pak: garbage bytes — the corrupt-owner diagnostic.
    const std::vector<uint8_t> ktxBase = Ktx(0x01);
    const std::vector<uint8_t> ktxMod = Ktx(0x02);
    const std::vector<uint8_t> ktxDev = Ktx(0x03);
    const std::vector<uint8_t> wav = {'R', 'I', 'F', 'F', 'b', 'e', 'l', 'l'};
    {
        tour::PakWriter w;
        w.AddBlob(
            tour::PakAssetKind::Texture,
            kStone,
            tour::BuildTexturePayload(kStone, -1, -1, -1, -1, std::span<const uint8_t>(ktxBase)));
        w.AddBlob(tour::PakAssetKind::Sound, kBell, wav);
        w.AddBlob(tour::PakAssetKind::Sound, kStone, wav);
        w.AddBlob(tour::PakAssetKind::SpriteSet, "extra/atlas", std::vector<uint8_t>{1});
        w.AddBlob(tour::PakAssetKind::Sdf, "extra/field", std::vector<uint8_t>{2});
        // THE PER-PAK IDENTITY TABLE (the "#ids" registry blob): the
        // record source — the paks are the authority (the manifest's
        // [ids] mirror died with appmanifest 2).
        const std::vector<tour::PakAssetIdRow> idRows = {
            {0x1000, smvk::kCatalogKindScene, "content/scenes/church.tour", "Church"},
            {0x2000, smvk::kCatalogKindTexture, kStone, ""},
            {0x3000, smvk::kCatalogKindMesh, "content/models/tree.geometry", ""},
            {0x4000, smvk::kCatalogKindSound, kBell, ""},
        };
        w.AddBlob(
            tour::PakAssetKind::Identity, tour::kPakAssetIdsPath, tour::WriteAssetIdsBlob(idRows));
        WritePak(tmp / "base.pak", w.Finalize());
    }
    {
        tour::PakWriter w;
        w.AddBlob(
            tour::PakAssetKind::Texture,
            kStone,
            tour::BuildTexturePayload(kStone, -1, -1, -1, -1, std::span<const uint8_t>(ktxMod)));
        WritePak(tmp / "mod.pak", w.Finalize());
    }
    {
        // The loose dev override: the RAW file bytes at the logical
        // path (a loose tree carries source files, not envelopes).
        WriteFile(tmp / "dev" / fs::path(kStone), ktxDev.data(), ktxDev.size());
    }
    {
        // broken.pak: garbage bytes — the corrupt-owner diagnostic's
        // archive. Its OWN identity table (the ghost texture row):
        // discovery refuses it at the light mount, and the ghost
        // texture's resolution reports the pak's own failure.
        tour::PakWriter w;
        const std::vector<tour::PakAssetIdRow> ghostRows = {
            {0x2500, smvk::kCatalogKindTexture, "content/models/ghost.png", ""},
        };
        w.AddBlob(tour::PakAssetKind::Identity,
                  tour::kPakAssetIdsPath,
                  tour::WriteAssetIdsBlob(ghostRows));
        WritePak(tmp / "brokenids.pak", w.Finalize());
        const std::vector<uint8_t> garbage(16, 0xEEu);
        WriteFile(tmp / "broken.pak", garbage.data(), garbage.size());
    }

    // A zero-initialized kind must never be accepted as a scene.
    // This is a new on-disk kind ABI: stale tables fail validation.
    {
        const std::vector<tour::PakAssetIdRow> nilRows = {
            {0x1000, smvk::kCatalogKindNil, "content/scenes/church.tour", ""},
        };
        const std::vector<uint8_t> blob = tour::WriteAssetIdsBlob(nilRows);
        std::vector<tour::PakAssetIdRow> parsed;
        std::string parseErr;
        Check(!tour::ParseAssetIdsBlob(blob, parsed, parseErr) &&
                  parseErr.find("kind byte") != std::string::npos,
              "cr.identity-nil-kind-rejected");
    }

    // ---- DISCOVERY (the record source: the paks' own tables) ---------
    // base.pak joins through its OWN identity table; brokenids.pak
    // carries a table whose ARCHIVE is garbage — the corrupt-owner
    // diagnostic's shape (0x2500's row resolves nowhere + names the
    // failure).
    ta::ContentRegistry reg;
    std::string err;
    Check(reg.DiscoverPak("base.pak", (tmp / "base.pak").generic_string(), err) && err.empty() &&
              reg.RecordCount() == 4,
          "cr.discovery-builds-records");
    Check(reg.DiscoverPak("broken.pak", (tmp / "brokenids.pak").generic_string(), err) &&
              err.empty() && reg.RecordCount() == 5,
          "cr.corrupt-owner-pak-joins");
    {
        // The reverse lookup + the join fields survive discovery
        // (the records ARE the pak's own rows).
        const ta::ContentRecord* stone = reg.Find(0x2000);
        const ta::ContentRecord* church = reg.Find(0x1000);
        Check(stone && stone->kind == smvk::kCatalogKindTexture && stone->pak == "base.pak",
              "cr.find-by-id");
        Check(reg.Find(smvk::kCatalogKindTexture, kStone) == stone, "cr.find-by-path-joins-id");
        Check(church && church->sceneName == "Church" && church->kind == smvk::kCatalogKindScene,
              "cr.scene-record-fields");
        Check(reg.Find(0x9999) == nullptr, "cr.unknown-id-null");
    }

    // ---- overrides ------------------------------------------------------
    // Precedence by registration order: dev (loose) FIRST — it wins;
    // mod second; base beneath both.
    std::string oErr;
    Check(reg.AddLooseOverride("dev", (tmp / "dev").generic_string(), oErr) && oErr.empty(),
          "cr.add-loose-override");
    Check(reg.AddPakOverride("mod", (tmp / "mod.pak").generic_string(), oErr) && oErr.empty(),
          "cr.add-pak-override");
    {
        // The name-uniqueness gate.
        std::string dErr;
        Check(!reg.AddPakOverride("mod", "whatever.pak", dErr) &&
                  dErr.find("already exists") != std::string::npos,
              "cr.duplicate-provider-name-refused");
    }

    // ---- THE CONVERGENCE CONTRACT (the headline) ------------------------
    // Both forms see the SAME effective provider — the loose override
    // (registered first) wins, the id form and the path form AGREE,
    // and the pager/backend split never shows (base bytes only once
    // the overrides above it are gone).
    {
        std::string idErr;
        auto idBytes = reg.Read(0x2000, idErr);
        std::string pErr;
        auto pathBytes = reg.Read(smvk::kCatalogKindTexture, kStone, pErr);
        Check(idBytes && *idBytes == ktxDev && idErr.empty(), "cr.id-read-sees-loose-override");
        Check(pathBytes && *pathBytes == ktxDev && pErr.empty(),
              "cr.path-read-sees-loose-override");
        Check(idBytes && pathBytes && *idBytes == *pathBytes, "cr.id-and-path-agree");
    }
    // The resolution carries the provider (the diagnostics form).
    {
        std::string rErr;
        ta::ContentRegistry::Resolution r = reg.Resolve(0x2000, rErr);
        Check(r.record && r.provider && r.provider->name == "dev" && r.providerIsOverride,
              "cr.resolve-names-winner");
        const uint64_t gen = reg.ProviderGeneration("dev");
        Check(gen == 1 && reg.ProviderEnabled("dev"), "cr.provider-generation-baseline");
    }
    // The shadowed list: EVERY provider serving the path, precedence
    // order (the winner first) — the collision report.
    {
        std::vector<std::string> provs = reg.ProvidersFor(smvk::kCatalogKindTexture, kStone);
        Check(provs.size() == 3 && provs[0] == "dev" && provs[1] == "mod" && provs[2] == "base.pak",
              "cr.providers-for-precedence");
    }

    // ---- the mod ladder (toggles reveal the layer beneath) --------------
    // Disable the loose override -> the MOD pak wins (both forms).
    Check(reg.SetProviderEnabled("dev", false), "cr.disable-loose");
    {
        std::string idErr;
        auto idBytes = reg.Read(0x2000, idErr);
        std::string pErr;
        auto pathBytes = reg.Read(smvk::kCatalogKindTexture, kStone, pErr);
        Check(idBytes && *idBytes == ktxMod, "cr.mod-wins-after-loose-disabled");
        Check(pathBytes && *pathBytes == ktxMod, "cr.mod-wins-path-form");
        Check(idBytes && pathBytes && *idBytes == *pathBytes, "cr.id-and-path-agree-mod");
    }
    // A toggle bumps the generation (a cached resolution's
    // invalidation signal); a same-value toggle is a no-op.
    Check(reg.ProviderGeneration("dev") == 2 && !reg.SetProviderEnabled("dev", false),
          "cr.toggle-bumps-generation");
    // Disable the mod -> the BASE pak wins. NOTE: base.pak has NO
    // adopted backend yet — this read rides THE PAGER LANE (the SMP8
    // light mount + one positional page read; no whole-image preload).
    Check(reg.SetProviderEnabled("mod", false), "cr.disable-mod");
    const auto checkVfs = [&] {
        std::string readErr;
        const auto typed = reg.Read(smvk::kCatalogKindSound, kStone, readErr);
        Check(typed && *typed == wav, "cr.same-path-preserves-kind");
        const auto atlas = reg.ReadPath("extra/atlas", readErr);
        const auto field = reg.ReadPath("extra/field", readErr);
        Check(atlas && *atlas == std::vector<uint8_t>{1} && field &&
                  *field == std::vector<uint8_t>{2},
              "cr.extra-vfs-kinds");
        Check(reg.ListPathsUnder("extra") == std::vector<std::string>{"extra/atlas", "extra/field"},
              "cr.extra-vfs-list");
    };
    checkVfs();
    {
        std::string idErr;
        auto idBytes = reg.Read(0x2000, idErr);
        Check(idBytes && *idBytes == ktxBase && idErr.empty(), "cr.base-wins-via-pager-lane");
    }
    // The adopted BACKEND lane: open the whole image, adopt it —
    // same bytes, and the provider's pager is released (the worker
    // + handle do not outlive the adoption).
    {
        std::vector<uint8_t> image;
        std::ifstream f(tmp / "base.pak", std::ios::binary);
        f.seekg(0, std::ios::end);
        image.resize(size_t(f.tellg()));
        f.seekg(0);
        f.read(reinterpret_cast<char*>(image.data()), std::streamsize(image.size()));
        auto img = std::make_shared<const std::vector<uint8_t>>(std::move(image));
        std::string bErr;
        auto backend = tour::PakBackend::Open(img, "base.pak", bErr);
        Check(bool(backend), "cr.backend-open");
        Check(reg.AdoptBackend("base.pak", backend), "cr.adopt-backend");
        Check(reg.HasBackend("base.pak"), "cr.has-backend");
        checkVfs();
        std::string rErr;
        auto bytes = reg.Read(0x2000, rErr);
        Check(bytes && *bytes == ktxBase && rErr.empty(), "cr.base-wins-via-backend-lane");
        // A path-only read through the same selection (a path with
        // NO catalog identity — the loose/mod files of the world).
        auto raw = reg.ReadPath(kStone, rErr);
        Check(raw && *raw == ktxBase && rErr.empty(), "cr.readpath-sees-winner");
        std::string nErr;
        Check(!reg.ReadPath("content/nothing.png", nErr) &&
                  nErr.find("no provider serves") != std::string::npos,
              "cr.readpath-unknown-refused");
    }
    // Re-enable everything: the ladder stands again (the loose
    // override's generation moved on — the resolution is FRESH).
    Check(reg.SetProviderEnabled("dev", true) && reg.SetProviderEnabled("mod", true),
          "cr.re-enable");
    {
        std::string rErr;
        auto bytes = reg.Read(0x2000, rErr);
        Check(bytes && *bytes == ktxDev, "cr.loose-wins-again");
    }

    // ---- kinds ---------------------------------------------------------
    {
        // The sound lane: id and path agree, raw .wav bytes.
        std::string idErr;
        auto idBytes = reg.Read(0x4000, idErr);
        std::string pErr;
        auto pathBytes = reg.Read(smvk::kCatalogKindSound, kBell, pErr);
        Check(idBytes && *idBytes == wav && idErr.empty(), "cr.sound-by-id");
        Check(pathBytes && *pathBytes == wav && pErr.empty(), "cr.sound-by-path");
        // The identity-addressed kinds refuse byte reads loudly.
        std::string sErr;
        Check(!reg.Read(0x1000, sErr) && sErr.find("identity") != std::string::npos,
              "cr.scene-bytes-refused");
        std::string mErr2;
        Check(!reg.Read(0x3000, mErr2) && mErr2.find("identity") != std::string::npos,
              "cr.mesh-bytes-refused");
        // A scene/mesh RESOLUTION answers the owning provider (the
        // identity join stands — no provider selection applies).
        std::string rErr;
        ta::ContentRegistry::Resolution r = reg.Resolve(0x1000, rErr);
        Check(r.record && r.provider && r.provider->name == "base.pak" && !r.providerIsOverride,
              "cr.scene-resolves-owner");
        // A kind with no record at that path resolves path-only
        // (no refusal — a texture at a sound's path is the sound
        // record's own join, this lookup simply has no row).
        std::string kErr;
        Check(!reg.Read(smvk::kCatalogKindShader, "content/shaders/x.spv", kErr) &&
                  kErr.find("no provider serves") != std::string::npos,
              "cr.no-record-path-only-refused");
        // An unknown id refuses loudly (the version-skew shape).
        std::string uErr;
        Check(!reg.Read(0x9999, uErr) && uErr.find("version skew") != std::string::npos,
              "cr.unknown-id-refused");
    }

    // ---- the honest refusals ---------------------------------------------
    // 0x2500's record exists (brokenids.pak's own table) but its owner
    // carries no such blob: the resolution answers the honest
    // no-provider form (the record is REAL — the bytes are not). A
    // garbage ARCHIVE never even gets this far: its discovery refuses
    // at the light mount, naming the archive.
    {
        std::string cErr;
        Check(!reg.Read(0x2500, cErr) && cErr.find("no provider serves") != std::string::npos &&
                  cErr.find("ghost.png") != std::string::npos,
              "cr.unserved-record-honest-refusal");
        // The garbage archive's discovery refusal (the corrupt-owner
        // case at ITS layer: a pak that cannot open joins nothing).
        ta::ContentRegistry garbage;
        std::string gErr;
        Check(!garbage.DiscoverPak("garbage.pak", (tmp / "broken.pak").generic_string(), gErr) &&
                  gErr.find("light mount") != std::string::npos,
              "cr.garbage-archive-refused-at-discovery");
    }
    // ---- a disabled base pak answers nothing -----------------------------
    {
        Check(reg.SetProviderEnabled("broken.pak", false), "cr.disable-broken-base");
        std::string dErr;
        Check(!reg.Read(0x2500, dErr) && !dErr.empty(), "cr.disabled-base-refused");
        reg.SetProviderEnabled("broken.pak", true);
    }

    // ---- the between-launches rebuild ------------------------------------
    // A FRESH registry + re-discovery replaces the state: the
    // overrides do not carry forward (a new launch builds its
    // provider stack anew).
    {
        ta::ContentRegistry reg3;
        std::string r1Err, r2Err;
        Check(reg3.DiscoverPak("base.pak", (tmp / "base.pak").generic_string(), r1Err) &&
                  reg3.DiscoverPak("broken.pak", (tmp / "brokenids.pak").generic_string(), r2Err),
              "cr.rebuild");
        auto infos = reg3.ProviderInfos();
        Check(infos.size() == 2 && infos[0].base && infos[1].base && infos[0].enabled &&
                  infos[1].enabled && reg3.RecordCount() == 5,
              "cr.rebuild-clears-overrides");
        std::string bErr;
        auto bytes = reg3.Read(0x2000, bErr);
        // A fresh discovery carries NO adopted backend — the pager
        // lane answers (one positional page read).
        Check(bytes && *bytes == ktxBase && bErr.empty(), "cr.rebuild-base-reads-pager");
    }

    // ---- THE DISCOVERY LANE (the .tapp-free form) ------------------------
    // A FRESH registry with NO manifest: the paks' own "#ids" registry
    // blobs build the record table + the provider set. This is the
    // per-pak identity metadata the .tapp retirement builds on —
    // one pak's discovery is a light mount + ONE page read, never a
    // whole image, never a manifest.
    {
        const std::vector<uint8_t> ktxDisc = Ktx(0x04);
        const fs::path discPak = tmp / "disc.pak";
        const fs::path plainPak = tmp / "plain.pak";
        const fs::path clashPak = tmp / "clash.pak";
        const fs::path badPak = tmp / "badids.pak";
        const std::vector<tour::PakAssetIdRow> discRows = {
            {0x1000, smvk::kCatalogKindScene, "content/scenes/d.tour", ""},
            {0x2000, smvk::kCatalogKindTexture, kStone, ""},
            {0x4000, smvk::kCatalogKindSound, kBell, ""},
        };
        {
            tour::PakWriter w;
            w.AddBlob(tour::PakAssetKind::Texture,
                      kStone,
                      tour::BuildTexturePayload(
                          kStone, -1, -1, -1, -1, std::span<const uint8_t>(ktxDisc)));
            w.AddBlob(tour::PakAssetKind::Sound, kBell, wav);
            w.AddBlob(tour::PakAssetKind::Identity,
                      tour::kPakAssetIdsPath,
                      tour::WriteAssetIdsBlob(discRows));
            WritePak(discPak, w.Finalize());
        }
        {
            // A well-formed pak WITHOUT the identity blob (the
            // refusal case — discovery never guesses).
            tour::PakWriter w;
            w.AddBlob(tour::PakAssetKind::Texture,
                      kStone,
                      tour::BuildTexturePayload(
                          kStone, -1, -1, -1, -1, std::span<const uint8_t>(ktxDisc)));
            WritePak(plainPak, w.Finalize());
        }
        {
            // A pak whose identity blob claims disc.pak's texture id
            // (the deployment-conflict case).
            tour::PakWriter w;
            const std::vector<tour::PakAssetIdRow> clashRows = {
                {0x2000, smvk::kCatalogKindTexture, "content/models/s/other.png", ""},
            };
            w.AddBlob(tour::PakAssetKind::Texture,
                      "content/models/s/other.png",
                      tour::BuildTexturePayload("content/models/s/other.png",
                                                -1,
                                                -1,
                                                -1,
                                                -1,
                                                std::span<const uint8_t>(ktxDisc)));
            w.AddBlob(tour::PakAssetKind::Identity,
                      tour::kPakAssetIdsPath,
                      tour::WriteAssetIdsBlob(clashRows));
            WritePak(clashPak, w.Finalize());
        }
        {
            // A pak whose identity blob is garbage bytes (the
            // malformed-table refusal).
            tour::PakWriter w;
            const std::vector<uint8_t> garbage = {1, 2, 3, 4, 5, 6};
            w.AddBlob(tour::PakAssetKind::Identity, tour::kPakAssetIdsPath, garbage);
            WritePak(badPak, w.Finalize());
        }
        ta::ContentRegistry reg2;
        std::string dErr;
        Check(reg2.DiscoverPak("disc", discPak.generic_string(), dErr) && dErr.empty() &&
                  reg2.RecordCount() == 3,
              "disc.discovers");
        // The convergent forms over DISCOVERED records (the pager lane
        // — the discovery's own cached pager serves; no backend).
        {
            std::string idErr;
            auto idBytes = reg2.Read(0x2000, idErr);
            std::string pErr;
            auto pathBytes = reg2.Read(smvk::kCatalogKindTexture, kStone, pErr);
            Check(idBytes && *idBytes == ktxDisc && idErr.empty(), "disc.id-read");
            Check(pathBytes && *pathBytes == ktxDisc && pErr.empty(), "disc.path-read");
            Check(idBytes && pathBytes && *idBytes == *pathBytes, "disc.forms-agree");
        }
        {
            // The record fields + the scene join's shape (an empty
            // name rides the single-scene inference at load time).
            const ta::ContentRecord* scene = reg2.Find(0x1000);
            Check(scene && scene->kind == smvk::kCatalogKindScene && scene->pak == "disc" &&
                      scene->sceneName.empty(),
                  "disc.scene-record");
            std::string rErr;
            ta::ContentRegistry::Resolution r = reg2.Resolve(0x1000, rErr);
            Check(r.record && r.provider && r.provider->name == "disc",
                  "disc.scene-resolves-owner");
            std::string sErr;
            auto sound = reg2.Read(0x4000, sErr);
            Check(sound && *sound == wav, "disc.sound-read");
        }
        // Idempotent re-discovery (same name, same archive).
        {
            std::string rErr;
            Check(reg2.DiscoverPak("disc", discPak.generic_string(), rErr) &&
                      reg2.RecordCount() == 3,
                  "disc.idempotent");
        }
        // A pak without identity metadata refuses loudly (recook —
        // never a guess, never silent).
        {
            std::string pErr;
            Check(!reg2.DiscoverPak("plain", plainPak.generic_string(), pErr) &&
                      pErr.find("identity metadata") != std::string::npos,
                  "disc.no-blob-refused");
        }
        // The malformed table refuses loudly.
        {
            std::string bErr;
            Check(!reg2.DiscoverPak("badids", badPak.generic_string(), bErr) &&
                      bErr.find("malformed") != std::string::npos,
                  "disc.malformed-refused");
        }
        // The deployment conflict refuses ATOMICALLY: no records, no
        // provider (the count + the provider table are unchanged).
        {
            std::string cErr;
            Check(!reg2.DiscoverPak("clash", clashPak.generic_string(), cErr) &&
                      cErr.find("conflict") != std::string::npos &&
                      cErr.find("disc") != std::string::npos,
                  "disc.conflict-refused");
            Check(reg2.RecordCount() == 3 && reg2.ProviderInfos().size() == 1,
                  "disc.conflict-atomic");
        }
        // The LENIENT form (the viewer's legacy lane,
        // requireIdentityBlob=false): a blob-less pak joins as a
        // PATH-SERVING provider — bytes, never identity rows (a
        // pre-identity pak in a multi-pak launch still resolves
        // cross-pak paths).
        {
            ta::ContentRegistry reg3;
            std::string lErr;
            Check(reg3.DiscoverPak("plain", plainPak.generic_string(), lErr, false) &&
                      lErr.empty() && reg3.RecordCount() == 0 && reg3.ProviderInfos().size() == 1,
                  "disc.lenient-joins-provider");
            std::string pErr;
            auto bytes = reg3.ReadPath(kStone, pErr);
            Check(bytes && *bytes == ktxDisc && pErr.empty(), "disc.lenient-serves-paths");
            std::string iErr;
            Check(!reg3.Read(0x2000, iErr) && !iErr.empty(), "disc.lenient-no-identity-rows");
        }
        // Overrides compose over discovered base providers: the loose
        // dev tree wins for BOTH forms, the toggle reveals the
        // discovered pak beneath.
        {
            std::string oErr;
            Check(reg2.AddLooseOverride("dev", (tmp / "dev").generic_string(), oErr),
                  "disc.override-registers");
            std::string rErr;
            auto bytes = reg2.Read(0x2000, rErr);
            Check(bytes && *bytes == ktxDev, "disc.override-wins");
            reg2.SetProviderEnabled("dev", false);
            std::string d2Err;
            auto base = reg2.Read(0x2000, d2Err);
            Check(base && *base == ktxDisc && d2Err.empty(), "disc.toggle-reveals-discovered");
        }
        // ---- THE ENUMERATION SURFACE (ListPathsUnder) ------------------
        // The anim-clip fallback's legacy hunt rides this: the provider
        // UNION under a prefix (loose children + pak TOC entries,
        // dedup + sorted), NEVER a traversal API.
        {
            // anim.pak: a demo/-tree of Texture-kind anim blobs (the
            // cooker's anim channel) — the legacy hunt's provider.
            const fs::path animPak = tmp / "anim.pak";
            {
                tour::PakWriter w;
                const std::vector<uint8_t> walk = {1, 2, 3};
                const std::vector<uint8_t> idle = {4, 5};
                // The anim channel's convention (pak_cooker): anim
                // clips ride Texture-kind blobs WRAPPED in the texture
                // envelope (PakServeVfsBytes unwraps them back).
                w.AddBlob(tour::PakAssetKind::Texture,
                          "demo/knight.anim0_walk.anim",
                          tour::BuildTexturePayload("demo/knight.anim0_walk.anim",
                                                    -1,
                                                    -1,
                                                    -1,
                                                    -1,
                                                    std::span<const uint8_t>(walk)));
                w.AddBlob(tour::PakAssetKind::Texture,
                          "demo/knight.anim1_idle.anim",
                          tour::BuildTexturePayload("demo/knight.anim1_idle.anim",
                                                    -1,
                                                    -1,
                                                    -1,
                                                    -1,
                                                    std::span<const uint8_t>(idle)));
                w.AddBlob(tour::PakAssetKind::Texture, "other/stuff.png", {6});
                w.AddBlob(tour::PakAssetKind::Mesh, "demo/cluster-internal.mesh", {7});
                // A blob under a DEEPER path (the one-level rule: the
                // child segment, not the whole tree).
                w.AddBlob(tour::PakAssetKind::Texture, "demo/sub/deeper.png", {8});
                WritePak(animPak, w.Finalize());
            }
            std::string aErr;
            Check(reg2.DiscoverPak(
                      "anim", animPak.generic_string(), aErr, /*requireIdentityBlob=*/false) &&
                      aErr.empty(),
                  "disc.anim-pak-joins");
            // The loose dev tree carries a demo child too (the union
            // dedups across providers).
            WriteFile(tmp / "dev" / "demo" / "loose_only.anim", ktxDev.data(), 1);
            reg2.SetProviderEnabled("dev", true);
            std::vector<std::string> demo = reg2.ListPathsUnder("demo");
            bool unionOk = demo.size() == 4 && demo[0] == "demo/knight.anim0_walk.anim" &&
                           demo[1] == "demo/knight.anim1_idle.anim" &&
                           demo[2] == "demo/loose_only.anim" && demo[3] == "demo/sub";
            Check(unionOk, "cr.list-paths-under-union");
            // Disabled providers drop out of the enumeration.
            reg2.SetProviderEnabled("anim", false);
            std::vector<std::string> demoDisabled = reg2.ListPathsUnder("demo");
            Check(demoDisabled.size() == 1 && demoDisabled[0] == "demo/loose_only.anim",
                  "cr.list-paths-under-disabled-excluded");
            reg2.SetProviderEnabled("anim", true);
            // The anim-lane read itself (the identity-free form): a
            // demo path serves its bytes through the provider union.
            std::string rErr;
            auto clip = reg2.ReadPath("demo/knight.anim0_walk.anim", rErr);
            Check(clip && clip->size() == 3 && (*clip)[0] == 1 && rErr.empty(),
                  "cr.anim-path-served");
        }
    }

    std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
    return g_failures != 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}

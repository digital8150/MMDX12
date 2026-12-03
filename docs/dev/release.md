# Release channels and update security

Stable / nightly, feed signing, release order. Index: [CLAUDE.md](../../CLAUDE.md).

- Release channels: stable = the tagged releases. Nightly = `.github/workflows/nightly.yml`, one build per master
  commit that passed CI (`tools/package_release.ps1 -NightlyBuild <n>`: version = next minor of CMakeLists' + `-nightly.<n>`,
  e.g. `3.4.0-nightly.12`; CMake `MMDX12_NIGHTLY_VERSION` -> `MMDX12_NIGHTLY`). The channel is fixed at build time
  (`updater::kNightlyBuild`, `kDefaultFeedUrl`), so another channel = another folder. A nightly cannot submit to the
  leaderboard, tells a new install once that its projects may not open in a stable version, and never fetches optional
  components (its zip has them). Zips: the `nightly` prerelease (the tag stays put; the feed's `commit` says which build
  is live). Update store: `/updates/nightly/` on the site.
  Security model: nothing a user installs may depend on the update server being honest. Every feed is signed away from the
  server (`core/FeedSignature.h`, RSA-PSS over the exact feed bytes, one key per channel, the public half in
  `updater::kFeedPublicKey`), the exe reads only a feed that verifies, and it refuses a feed without the hashes: they cover
  the zip, the manifest and every object. A lite install's component fetch checks the installed version's manifest
  against the signed feed's `manifests` map (version -> hash), so that map keeps every version out there. Old versions
  read the plain fields next to the signed bytes. Nightly signing: the publish job (secret `NIGHTLY_SIGN_KEY`). Stable signing:
  the website repo's `sign-feed` workflow (its own key, secret `STABLE_SIGN_KEY`; a new key also changes `PUBLIC_MODULUS` there and
  `kFeedPublicKey` here; losing it means restoring the secret from the offline copy). Nightly build job: no
  secrets, no compile cache, hash-pinned downloads. Publish job: runs no repository code, actions pinned to commits, deploy
  environment limited to master. The gate job only passes a master push by the repository owner (`workflow_run` also
  fires for a fork's branch named master) and sends a range holding anyone else's pull request to the `nightly-review`
  environment for approval. It takes the range's start from the `nightly` release's notes (written last by the publish
  job), never from the update server, and a missing start or a failed comparison means review. The owner's manual
  `workflow_dispatch` run checks no range and publishes without review. Keep server names, paths and accounts out of this repository, the workflow and its logs: they
  live in Secrets and in CLAUDE.local.md.
  Stable release order: `package_release.ps1 -Version x.y.z` -> `make_update.py` + upload the store -> GitHub release -> in
  the website repo commit the manifest hash in `src/data/update_manifests.json` -> run its `sign-feed` workflow with the version
  (it refuses a feed the app would refuse, or a key that is not the app's, and commits `src/data/update_signature.json`) ->
  pull + deploy (the site's build fails when the signature is not for the latest release). The zip and store go first:
  the signed feed that names them must never be live before them.
  Tests: `tools/update_e2e.py` / `tools/components_e2e.py` run a real exe against honest and lying stores; they need a
  build that trusts a throwaway key (`-DMMDX12_FEED_TEST_KEY=`, `tools/sign_feed.py new-test-key`, see update_e2e.py's
  header), which `package_release.ps1` refuses. `updater_feed_test` (CI) checks what `FetchFeed` accepts.

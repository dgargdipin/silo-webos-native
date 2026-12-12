# Progress — silo-webos-native

## M0 — Toolchain spike

### 2026-12-12 — Lead review Tasks 1–2 (Project Lead consult)
- Ground truth verified by Lead (not delegated): Kodi webOS source is fork
  `sundermann/xbmc@eb2311443987a91a762cb7b5eea17b3bb64fc7d0` (sparse clone `/tmp/kodi-src`);
  upstream `xbmc/xbmc` has no `platform/webos`. Layout: `platform/linux/*WebOS*`,
  `cores/VideoPlayer/*WebOS*`, `windowing/wayland/*WebOS*`.
- **Corrections to plan/spec assumptions:** target triple is `arm-webos-linux-gnueabi`
  (32-bit Cortex-A53 softfp), **not aarch64**; sysroot primary is the buildroot-nc4
  unofficial NDK tarball (Kodi practice), not OSE/commercial SDK.
- Task 2 contract answered with file:line citations in `docs/kodi-reference.md`:
  elementary-packet feed (proven), pipeline-owned clock (proven), flush+setTimeToDecode
  seek (proven), no-restart audio switch iff webOS≥6 (proven, Kodi silent-fail bug noted),
  exported video plane (proven), passthrough/transcode audio (proven), HDR/DV handling
  with HDR10+ strip + DV P7→P8 (proven mechanism, visual spike in M1).
- Codex Lead consult run read-only (`codex exec -m gpt-6.2-sol`, xhigh): rulings R1–R11
  adopted, incl. top risk = LG private C++ ABI drift across firmware (smoke-test first
  under Silo app ID on target TV) and exact Task 1 probe exit-code spec (1/2/0).
  Full rulings: `docs/team-native-m0/lead-review-m0.md` §4.
- Binding Dev instructions (Tasks 1–2): lead-review §5. Docs-only commit; no device
  interaction, no app builds.

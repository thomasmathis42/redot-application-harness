# File-operation differential fixture

A small game laid out the way a real project is, for the FileSystem dock cases of
[`tests/differential`](../../differential/README.md) (`files-*`). They use this project instead of
`tests/fixtures/differential` because moving, renaming, duplicating and deleting need imported
textures, scripts with `.uid` sidecars, an autoload, a file-typed project setting (the icon), global
classes and scenes that instance each other.

- `main.tscn` (the main scene) instances `entities/player.tscn` and `ui/hud.tscn`; the player uses
  `scripts/player.gd`, `art/hero.png` and instances `entities/weapon.tscn`; `entities/enemy.tscn`
  instances the weapon too; `entities/props/crate.tscn` uses `art/sword.png`.
- `scripts/globals.gd` is the `Globals` autoload; `scripts/stats.gd` is the global class `Stats`, used
  by `data/stats.tres` and preloaded by `scripts/player.gd` (a reference the dock does not rewrite).
- `art/icon.png` is `application/config/icon`.
- `lonely.tscn`, `unreferenced/` and `legacy/` hold files nothing depends on; `legacy/` also holds
  a second `hud.gd` and an `entities` folder that the overwrite cases collide with.
- The `.uid` and `.import` sidecars are committed, as a project under version control has them, so
  the goldens list only what an operation changed. `addons/rah_ct` is only the hook through which the
  harness pins editor settings.
- `scripts/loader.gd` spells `data/stats.tres` as a relative path (`load("../data/stats.tres")`), which the
  dock does not rewrite; the E26 result assertions look for it. `addons/rah_extra` is a sibling add-on that
  is not the bridge: the protection cases overlay the real bridge next to it and check it stays operable.
- `orphans/enemy.gd.uid` and `scripts/orphan.gd.uid` are stray sidecars (no file beside them), which
  the sidecar guard cases move, rename and copy a script onto.

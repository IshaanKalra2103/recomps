# recomps

A directory of static recompilations - games whose original machine code has been translated
into native code for modern platforms, with a focus on running them natively on Apple Silicon
Macs.

> [!IMPORTANT]
> Nothing from any game lives in this repository: no game files, no assets, no generated or
> prebuilt code from a game. Every project here needs your own legally acquired copy of the game.

## The directory

| Game | Original platform | Mac | Project | Made by |
|---|---|---|---|---|
| Deadpool (2013) | PC, x86 · UE3 · D3D9 | Native arm64 + Metal | [`ports/deadpool`](ports/deadpool) | [Ishaan Kalra](https://github.com/IshaanKalra2103) |
| Dreamfall: The Longest Journey (2006) | PC, x86 · Shark 3D · D3D9 | Native arm64 + Metal | [ivan-nekrasov/dreamfall-recomp](https://github.com/ivan-nekrasov/dreamfall-recomp) · [`ports/dreamfall`](ports/dreamfall) | [Ivan Nekrasov](https://github.com/ivan-nekrasov), built on [recomp-kit](https://github.com/veritr1x/recomp-kit) |
| Spider-Man: Edge of Time | Xbox 360 | Yes (via MoltenVK) | [goliathret/EdgeOfTimeRecomp](https://github.com/goliathret/EdgeOfTimeRecomp) · [`ports/edge-of-time`](ports/edge-of-time) | [Graine25](https://github.com/Graine25) and the [EdgeOfTimeRecompiled contributors](https://github.com/goliathret/EdgeOfTimeRecomp#credits), built on the [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) |

Projects made elsewhere are linked as git submodules under `ports/` (a pointer to the author's own
repository, not a copy) - get their releases, support and updates from them, and star their work.
Clone with `git clone --recursive` to fetch them.

## Adding a recomp

Open a pull request that adds a row to the table and, for an external project, a submodule:

```bash
git submodule add https://github.com/<owner>/<repo> ports/<game-name>
```

An entry should be a static recompilation (not an emulator wrapper), build or install from the
player's own game files, and credit its authors. Native ports that live in this repository go in
`ports/<game-name>/` with their own README and installer.

## License

The code in this repository's own ports is MIT licensed (see [LICENSE](LICENSE)). Linked projects
keep their own licenses. All game titles and trademarks belong to their owners; these are
unofficial fan projects.

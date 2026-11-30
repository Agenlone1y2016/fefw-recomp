# Security

The runtime, the tools and the launcher run native code on your PC and read files you give them: game dumps, NSO modules, save data,
mods, shader and texture caches, and downloaded update or upscaler packages. A bug in how they parse those files, or in how they
handle memory, can be a security problem.

If you find one, report it privately through the repository's Security tab ("Report a vulnerability"). Do not open a public issue.
Please include the commit, what you did and what happened.

Things we treat as security problems:

- a crafted NSO, ROM, save, cache or mod archive file that crashes or runs code in the loader, the runtime, the launcher or a tool
- the launcher, self-updater, mod installer or a setup step writing outside its expected folders, or writing to the dump
- the recompiler or a tool executing something from an input file
- unsafe network downloads or UI injection in the launcher (update checks, upscaler downloads, mod browsing)

Code mods (native DLLs in a mod's `exefs/` folder, when enabled) run arbitrary native code on your PC by design and are outside this
scope. Everything else (crashes with normal files, graphics bugs, wrong behaviour) goes through the normal issues. Only `master` gets
fixes.

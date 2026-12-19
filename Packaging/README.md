# Installing psh alongside Zsh

The development branch installs psh and all seven pinned customer packages together.
It retains `ZSH_VERSION=5.9.2`, `zsh/*` module identities, native package names,
and the usual personal startup filenames. It does not replace the system Zsh,
alter personal startup files, or change the account's login shell.

The current release candidate is **1.0.0-rc13**. `psh --version` reports
`psh 1.0.0-rc13 (zsh 5.9.2)`; `$ZSH_VERSION` and module/function directories
remain based on Zsh 5.9.2. [Compatibility limits](../COMPATIBILITY.md) and
[original RC validation](../Releases/1.0.0-rc0.md) describe the tested scope.
The [round-71 maintenance iteration](../Perf/round71.md) records development
validation of the pattern-status fix; it is not an activation certificate.
The [original release-profile notes](../Releases/rc0-release-profile.md) describe
the rc0 configuration and debugger symbols. See the [public rc0 notes](../Releases/1.0.0-rc0.md)
for source-release instructions and compatibility limits.

The [first installed release's validation record](validation-2026-11-07.json)
contains executable and native-module hashes, pinned revisions, suite results,
and the protection-check summary. Full local logs remain under `.work/package/`.
The [component packaging fix](validation-2026-11-07-components.json) records the
subsequent repair and its installed-package regression tests.

## Layout

| Entry | Purpose |
| --- | --- |
| `/usr/local/bin/psh` | Public executable, through `current` |
| `/usr/local/bin/psh-config` | Discover this release's package and SDK paths |
| `/usr/local/psh/current` | Active release symlink |
| `/usr/local/psh/releases/1.0.0-rc13-<digest>/bin/psh` | Versioned executable |
| `<release>/libexec/pshd` | Bundled per-invocation `pshd` runtime (`psh-config --pshd`) |
| `<release>/lib/psh/5.9.2/` | `psh/pshd.so`, `psh/json.so`, `psh/toml.so`, `psh/sqlite.so`, `psh/util.so`, `psh/prof.so`, `zdraw.so`, `zcurl.so`, `zmdown.so`, and stock `zsh/*.so` (with split `.debug` files) |
| `<release>/share/psh/5.9.2/functions/` | Stock functions, completions, and package autoloads |
| `<release>/share/psh/5.9.2/scripts/` | Package libraries, data, documentation, and licences |
| `<release>/bin/.debug/psh.debug` | Separate debugger symbols for the stripped executable |
| `<release>/include/psh/` | Matching native module SDK (`config.h` and `Src/` headers) |
| `<release>/share/man/` | Private manual pages, including `psh(1)` |
| `/usr/local/psh/site-functions/` | Optional local psh functions |
| `/usr/local/psh/etc/` | Optional global `zshenv`, `zshrc`, `zprofile`, `zlogin`, `zlogout` |
| `/usr/local/psh/state/` | Active-release record and `/etc/shells` backup |

The release's compiled default `module_path` and `fpath` point to its own
directories. Configure's otherwise implicit system Zsh site-function fallback
is disabled. Global startup files also use the private psh directory. Existing
personal `~/.zsh*` files, or `$ZDOTDIR/.zsh*`, retain their normal meaning;
assignments in those files can override lookup paths as in Zsh.

Each binary pins the paths of its release. Switching `current` therefore leaves
already running shells using their original matching modules. Keep old release
directories while any process still uses them. The development `./psh` produced
by `Perf/build.py` remains a separate executable with development paths.
After upgrading, start a new psh process. Recreate any application trial that
cached a versioned package path, using the current `psh-config --script-dir`.

## Host startup environment (rc2)

The private global directory does not inherit `/etc/zshrc` or `/etc/zprofile`.
On a fresh installation this can leave `LANG` unset or omit `~/bin` from PATH,
even though the same account works in system Zsh. rc2 adds an explicit startup
configuration step to the workflow below. Merely rebuilding the executable does
not repair an empty configuration directory.

`Packaging/install.py startup` previews the exact files to create.
`sudo python3 Packaging/install.py startup --apply` creates missing files only,
root-owned and mode 0644. Existing files, even empty files and symlinks, are
preserved; review and merge needed changes yourself if they implement a different
policy. This step changes shared psh configuration for subsequently started psh
processes, including older installed releases. Running shells retain their
environment. There is no account-shell or personal-startup modification.

The characterized defaults are:

- **Mageia:** append `~/bin` and source `/etc/profile.d/lang.sh` with the same sh
  emulation as system Zsh, in interactive `zshrc` (login and non-login).
- **AlmaLinux:** append `~/bin` and initialize locale in login `zprofile`; also
  initialize locale in non-login interactive `zshrc`, under localized ksh emulation.
- **Other distributions:** no guessed defaults. Review that host's system Zsh
  startup policy and configure the private files before verification.

The distribution helper chooses the locale, including its rules for inherited
variables, `/etc/locale.conf`, `~/.i18n` and LC overrides. psh does not force a
particular UTF-8 locale. Other distribution aliases, prompts, key bindings and
profile scripts are outside these defaults; this is scoped environment
integration, not a complete copy of system Zsh configuration.

Verification compares locale values, the external process character map and
`~/bin` command execution with system Zsh across 63 cases, including disabled
startup, noninteractive, login and interactive modes. A mismatch blocks
activation. The OMZ gate now enables actual global startup files. Activation
requires matching binary, test-source and startup-input evidence; after editing
startup files, rerun verification. Do not run the framework gate as root.

For an existing rc0/rc1 installation, the startup preview/apply commands can
repair host configuration before building rc2. Preserve customized files and
review the proposed missing-file contents first. Previously repaired installations
need no duplicate hook. For rollback of newly generated files, remove only those
files after checking that they have not subsequently been customized. Switching
release binaries does not roll back this shared host configuration.

## Build, test, and activate

Use Python 3.12+, Git, Make, a C compiler, Autoconf/Autoheader, Yodl, wide-character
ncurses and PCRE2 development files (`pcre2-config`), and libcurl development
files >= 8.16.0 with `pkg-config`. Project tests also use Python, OpenSSL, `tic`, and standard Unix
utilities. No downloaded dependency or system package change is performed by
these scripts. Builds target the current machine and its installed libraries.
When system Zsh ships `zsh/db/gdbm`, psh enables the matching module and requires
the GDBM development headers and library. This selection is part of the build
digest, and verification still checks the full system module inventory.
The split-symbol default additionally uses GNU `objcopy` and `strip` and checks
ELF64 little-endian runtime sections and dynamic exports before/after. Use
`--symbols embedded` to retain symbols in the executable. The default
`--profile release` disables Zsh debug assertions; `--profile debug` enables
them for development and gives the build a distinct digest. Symbol storage is
independent of assertions: both profiles use `-O2 -g`, with explicit `LDFLAGS=-g`
to prevent configure from stripping symbols before the separate debugger file
is created. Native modules retain the exact bytes exercised by their suites.
The separate debug file is installed too, so this reduces executable size rather
than promising an equivalent reduction in total installation space.

### Compiler optimization profiles

The ordinary build retains `--optimization standard`. GCC users can build a
separate profile-guided candidate with:

```sh
python3 Packaging/build.py --optimization pgo
```

This performs an instrumented build, executes checked offline core and bundled
JSON workloads, then cleans and rebuilds with the resulting profile. It does
not source personal startup files, access services or use the customer's scene
projects for training. Training modules, gcov data, input hashes, compiler
identity and logs remain in the candidate's private work directory. Existing
work directories and profiles are never silently reused. Training/configuration
failures stop the build; they do not silently produce an untrained release.

PGO currently requires GCC with `-fprofile-partial-training` support. Unexecuted
functions and optional modules retain ordinary compiler heuristics; missing
optional-module profiles are recorded in `training.json`. Core training data is
required for execution, parameters, arithmetic, strings, patterns and allocation.
Configure probes use ordinary flags so unrelated `conftest` programs cannot
contaminate profile data. The final executable has no profiling instrumentation.

`--optimization lto` and `--optimization pgo-lto` are also available for measured
compiler experiments. They are separate choices, not automatic promises of
better performance. The build digest records the compiler, profile and flags.
Every choice still needs the same package and unchanged-OMZ verification before
activation. Standalone zcurl builds use a private source copy instead of
overwriting the shared Vendor build cache.

Staged distribution directories have group/other write permissions removed,
including parents of `functions/`, regardless of the invoking umask. This keeps
completion security auditing effective under both `0022` and `0002`; it never
changes permissions on personal files, source directories or the stable Zsh.

Use the private installer below for installation. The retained upstream
`make install` target follows configure's Zsh defaults and can target a Zsh
installation; it is not the psh installation workflow.

Run the build and tests as your normal user. Use `sudo` only for installation:

The activation verifier currently requires an Oh My Zsh checkout to exercise
the framework compatibility gate, even if you do not use that framework daily.
It uses isolated test homes and does not install Oh My Zsh or edit your startup
files. A checkout can be selected with `Packaging/verify.py verify
--ohmyzsh-root PATH`. The uninstalled core trial in the release notes does not
require Oh My Zsh.

```sh
python3 Packaging/build.py
python3 Packaging/verify.py snapshot
sudo python3 Packaging/install.py candidate
# Review missing global startup defaults; existing files are preserved.
python3 Packaging/install.py startup
sudo python3 Packaging/install.py startup --apply
python3 Packaging/test.py
python3 Packaging/verify.py stage-modules
sudo python3 Packaging/install.py refresh-modules
python3 Packaging/verify.py verify
# Preview /etc/shells: activation appends /usr/local/bin/psh if absent.
sudo python3 Packaging/install.py activate
```

The candidate is installed into an inactive versioned directory so test children
can use its real compiled paths. The public executable and shell registration
are published only after successful validation. Activation appends exactly
`/usr/local/bin/psh` to `/etc/shells`, preserving the existing entries and saving
a backup. It refuses unrelated existing public entries.

Verification also runs the native-library compatibility gate as the normal
user. It compares libc codec loading and explicit ELF preloading against system
Zsh using a compiled fixture in the build's private directory. No system loader,
NSS, locale or startup configuration is edited. Activation requires a passing
report matching the candidate binary and current test sources. The tested host
supports all seven cases; unavailable locale/interface coverage is recorded
explicitly. See [round 40](../Perf/round40.md).

Existing safe releases, including rollback candidates, can refresh this evidence:

```sh
python3 Packaging/verify.py native-loaders --build /path/to/build.json
```

The round-39 thread-locale formatter candidate is withdrawn after confirmed
native callback regressions. Its earlier successful tests remain historical
evidence; it is not an activation or release candidate. Compiler-profile gains
and all 27 preceding core optimizations remain in development.

Oh My Zsh is now a required compatibility gate for private development and
activation. The normal-user verifier tests the checkout at `~/.oh-my-zsh`, with
the literal theme/plugin choices and numeric history limits from `.zshrc`, plus its configured syntax
highlighter, in isolated interactive homes. Personal startup files, secrets and
unrelated startup programs are not sourced. All framework/theme/plugin files
remain unchanged; update checks are disabled only in those test sessions and
completion security auditing stays enabled. Use `--ohmyzsh-root PATH` with the
verifier to select another checkout.

The inherited-`FPATH` profile runs even when the launcher does not export
`FPATH`: the gate obtains the reference shell's default function path in that
case. Switching the test launcher from Zsh to Bash cannot silently remove this
coverage.

Activation refuses missing, failed, stale or different-executable OMZ evidence.
Only the unprivileged verifier executes framework code. Refresh the gate for an
existing release, including a rollback candidate, without rerunning its build:

```sh
python3 Packaging/verify.py ohmyzsh --build /path/to/build.json
```

The standalone test supports explicit `--theme`, repeated `--plugin` and
`--syntax-highlighting` inputs when configuration cannot be read as literal
values. The [coverage report](../Perf/round21.md) records the tested revisions,
interactive operations and limitations.

Legacy OMZ checkouts without the async prompt API retain their own prompt
implementation. The gate records that limitation and exercises actual ZLE
descriptor callbacks with a test worker instead. For checkouts that do not
compile completion dumps, only the disposable test cache is compiled by the
fixture; compiled-cache handoff checks still run. History recall uses an entry
loaded from the fixture's history file, including warm and interpreter-handoff
sessions. Framework, theme, plugin and personal startup files remain unchanged.

Build inputs determine the release digest. An existing build directory is
retained rather than overwritten. Each command accepts `--build PATH` to select
a previous `build.json`; the default is `.work/package/latest.json`. Logs,
local protection snapshots, test reports, and the validation receipt remain in
`.work/package/<release>/`. Protection snapshots contain file metadata and hashes;
keep them local.

`Packaging/test.py` runs the full upstream shell suite through
`Packaging/core-test.py`, using the exact installed ELF through a private
symlink named `zsh`. Hardcoded upstream child paths and configured module-file
paths are routed to the installed executable/modules in a disposable harness.
This preserves upstream diagnostic-name expectations; direct `psh` identity,
option listings, startup and package loading are tested separately.
All seven project suites also use the installed shell, with a private `zsh`
executable shim for tests that hardcode that name.
The shim selects the installed candidate; it is never installed globally.
Native project builds use disposable clones of the configured psh source tree.
The module refresh publishes the exact `.so` files exercised by those suites.
Final verification checks native loading paths, installed libraries and entity
data, interactive login startup in a PTY with temporary dotfiles, source hashes,
and the unchanged stable Zsh installation. Release-profile verification also
checks the DEBUG setting in the matching SDK and compares terminal loading against system Zsh for unset, empty, invalid and
valid TERM values. An active release's modules cannot be refreshed in place.

It also checks the installed zdraw component files and their relative library
dependencies, then runs the upstream change-gutter rendering assertions against
the installed component and native module in a PTY. Run that regression alone
with `python3 Packaging/test-installed-components.py`.

Verification also compares the installed stock module inventory with
`/usr/bin/zsh`, refusing activation if an existing module is absent from psh.
PCRE2 support is explicitly enabled; it is optional and off by default in the
upstream source configuration.

## Use the bundled packages

Start a trial shell using the private default function path:

```sh
env -u FPATH /usr/local/bin/psh
```

Zsh honors an inherited `FPATH`. This machine's current interactive Zsh exports
a path containing its own system functions and personal plugins; psh preserves
that environment-variable behavior. Clearing `FPATH` for this child process
lets psh initialize its private defaults before reading your normal startup
files. It does not change the parent shell, your dotfiles, or core semantics.
If `FPATH` is unset already, plain `psh` selects the private defaults too.

The current local zcoder checkout can automatically re-execute its own private
Zsh and prefer its own native modules. To test this psh and its bundled modules
specifically, use this launch form (no zcoder files need changing):

```zsh
env -u FPATH ZCODER_RUNTIME=system /usr/local/bin/psh -dfc '
  zmodload zdraw zmdown zcurl || exit
  _psh_entry=$1
  shift
  source "$_psh_entry" "$@"
' psh "$HOME/dev/ai/zaguan/labs/zcoder.zsh/zcoder.zsh"
```

Here zcoder's `system` setting means to keep the invoking shell. Preloading the
native modules makes its existing loaders retain these tested copies. Put any
zcoder arguments after the filename. This is a launch recipe, not a claim that
the complete application session has been tested.

Loading remains explicit, so shell startup does not acquire package side effects:

```zsh
zmodload zdraw zcurl zmdown
autoload -Uz zjson zjson_quote zhtml2md zoup zdraw-ui
zjson                         # source the complete JSON library
zjson_quote 'hello'           # public zjson_* APIs can also load lazily
print -r -- "$REPLY"
autoload -Uz ztoml_parse ztoml_get
ztoml_parse 'port = 8080' && ztoml_get port && print -r -- "$ZTOML_TYPE $REPLY"
zhtml2md <<< '<p>Hello &amp; welcome</p>'
zoup clean --stdout -- '<p>Hello<script>discard()</script></p>'
zmdown --plain --text '**Hello**'
zdraw-ui                      # load the existing drawing helpers
```

The original source entry points remain available when applications need them:

```zsh
source "$(psh-config --script-dir)/zjson/zjson.zsh"
source "$(psh-config --script-dir)/ztoml/ztoml.zsh"
source "$(psh-config --script-dir)/zcurl/zcurl.zsh"
```

Reusable zdraw components keep their upstream relative paths, including
`zdraw/examples/components/change-gutter.zsh`, `linked-detail.zsh`, and
`status-strip.zsh` below `psh-config --script-dir`. These are runtime helpers used
by applications, despite living under `examples/` upstream. For example:

```zsh
source "$(psh-config --script-dir)/zdraw/examples/components/change-gutter.zsh"
```

Use `psh-config --module-dir`, `--function-dir`, `--headers-root`, `--mandir`,
`--pshd`, `--prefix`, or `--version` for the other paths and project identity.
`psh-config --version` returns `1.0.0-rc13`. Use `--zsh-version` for `5.9.2`
and `--build-id` for the source/settings digest. A new native module must use this
release's SDK and be tested with this executable. Do not copy a system Zsh `.so`
into psh just because the version string matches. Applications that hardcode
their own module directories or an external `zsh` command still select those
explicit paths; edit or override those application settings when testing psh.

Read the private manual with `man -M "$(psh-config --mandir)" psh`.

The source imports and full file hashes are recorded in
[`Vendor/sources.json`](../Vendor/sources.json). The five ZaguanLabs modules
(`zdraw`, `zjson`, `zmdown`, `zcurl`, and `zoup`) are pinned as Git submodules
under `Vendor/` (configured in [`.gitmodules`](../.gitmodules)).
`zhtml2md` and `ztoml` are pinned source snapshots. ztoml uses SHA-256 Git
object IDs, so its manifest entry records the full upstream commit alongside
the individual file hashes. Source archives created by
`Packaging/source-release.py` inline the pinned submodule trees so extracted
tarballs still build and test without Git. Native rendering and network code
still link the system ncurses/libcurl libraries normally.

Recorded local patches live under `Vendor/patches/` and are listed in each
import's `psh_patches` metadata alongside the patch, upstream, and patched file
hashes. Both `Packaging/build.py` and `Packaging/test.py` apply the conditional
scope-index acknowledgment patches to disposable build/test copies of `zdraw`,
`zcurl`, and `zmdown`, keeping the submodule working trees clean upstream
checkouts. Package construction and verification reject any source or patch
whose bytes differ from the manifest. Modules built with the psh cooperation
API require that matching psh core; ordinary Zsh-header source builds skip the
conditional calls.

## Returning to Zsh

Exit the trial psh session to return to the launching shell. Installation does
not run `chsh`. If you later choose psh as your account login shell, make that
separate choice after testing your normal startup and applications.

For a later psh upgrade, retain the previous release and its validation record;
the active symlink can be returned to that directory. Do not delete a release
still used by running shells. For complete removal, first ensure no account uses
`/usr/local/bin/psh` as its login shell, remove that exact line from `/etc/shells`
while preserving subsequent edits, and remove only the psh public links and
private installation tree. The installer records release file manifests in
`<release>/psh-install.json`; the system Zsh paths are outside that tree.


## Source RC artifacts

Use the attached `psh-1.0.0-rc0.tar.xz` release asset for an archive build. It
includes the verified upstream baseline needed by `Perf/build.py`; GitHub's
automatic source snapshots do not include that extra baseline archive. A Git
clone can obtain the baseline through the upstream tag instead.

Maintainers create the source artifact from a clean committed tree:

```sh
python3 Packaging/source-release.py --ref HEAD --output .work/releases/rc0-release-profile
```

An existing source archive is never overwritten with different bytes. During
private rc0 iteration, select a fresh `--output .work/releases/<checkpoint>`
directory and retain the earlier source artifact. `--ref` must identify the
committed inputs being packaged. The original rc0 tag remains a checkpoint.

The result under the selected directory includes a source tarball,
`SHA256SUMS` and commit/tree/baseline metadata. It excludes local caches and
protected-file snapshots. Tar metadata and compression are deterministic for
the same source commit. The source archive carries the vendored sources and
licences; it does not claim a prebuilt binary will run on another distribution.

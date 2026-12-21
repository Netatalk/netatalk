# AGENTS.md

Instructions for AI coding agents working in the Netatalk repository, a C11 AFP file server built with Meson.
They hold for every agent and tool, and for contributors outside the Netatalk team as much as for its members.

## Project policies

Read the policy that governs a task before you start it. Where this file conflicts with one of the policy files
below, the policy wins: tell your user, because the conflict is a defect in this file. Where this file only adds a
stricter rule, follow both. Where neither covers a question, ask your user.

- [CONTRIBUTING.md](CONTRIBUTING.md): branching (rebase merges only), stable branches, commit messages, PR titles
  and review, tests, documentation, the licence header, coding standards, and AI-assisted contributions.
- [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md): applies to every issue, PR, review comment and reply you draft.
- [SECURITY.md](SECURITY.md): supported versions and the private reporting of vulnerabilities.
- [COPYRIGHT](COPYRIGHT) and [COPYING](COPYING): the project's licences; a file's header, or a module's own notice
  such as `contrib/macipgw/COPYRIGHT`, says which applies to it. New code is GPL v2.
- [README.md](README.md), [INSTALL.md](INSTALL.md) and [CONTAINERS.md](CONTAINERS.md): what Netatalk is, how to
  build it, and its container images.
- [doc/developer/developer.md](doc/developer/developer.md) (architecture and a reading guide),
  [doc/developer/c-coding-standards.md](doc/developer/c-coding-standards.md), and [test/README.md](test/README.md)
  (where a test belongs).

## Working as an agent

AI is a tool, not an author (CONTRIBUTING.md, "AI assisted contributions"): the person who submits a change reads
every line of it and answers for its correctness, security, maintainability and licensing.

- Design decisions belong to the person you work for: put the options and their costs to them, and let them choose.
- Write code from this tree and the AFP protocol, the contract between client and server: its specification,
  Apple's AFP Programming Guide and AFP Reference, is at [afp.fyi](https://afp.fyi/), and the spectest in
  `test/testsuite/` checks the replies afpd gives. Where code would come from another project, name its source and
  licence to your user first: AI-generated code must not plagiarize copyrighted code or bring in code under an
  incompatible licence (CONTRIBUTING.md).
- Never push, open a PR, post a comment or publish anything on GitHub unless your user asks you to.
- Never add an AI co-author trailer or a "Generated with" line to a commit or a PR.

## Workflow

Every change follows this routine, in order, and skips no step:

> Create plan, design-review plan repeatedly until no critical, high or medium issues. Create local branch,
> implement plan locally, code-review local branch repeatedly until no critical, high or medium issues. Push and
> create PR (non-maintainers must push to their own fork).

The push (step 5) waits for your user's agreement, and the routine's non-maintainers are contributors outside the
Netatalk team (CONTRIBUTING.md). In a fork's clone, first add the project as a remote that tracks only its main
branch, `git remote add -t main upstream https://github.com/Netatalk/netatalk.git` (its `gh-pages` branch alone
holds over 500 MB of CI charts), and run `git fetch upstream` before each step that reads the base. Where
`upstream` already exists (GitHub's fork guide and `gh repo fork` both make one that tracks every branch), run
`git remote set-branches upstream main` instead. For a stable branch or the branch of a PR the change depends on,
add it with `git remote set-branches --add upstream <branch>`; for a PR from another fork, ask your user how to
proceed.

1. **Plan.** For a bug, first reproduce it on the base branch (a failing test, or the reply or log line that shows
   it); if it does not reproduce, tell your user. Before you change product code, write the plan, with no decision
   left open:
   - the requirement, the base commit, the design and the alternatives not taken;
   - every function the change edits, with its direct callers, from the knowledge graph in the Open Knowledge
     Format (OKF, below) and a whole-word search of the tree for its name and for any table that holds it, and its
     direct callees, from the graph and a read of its body (the graph leaves out `test/` and can miss a call);
   - the tests that prove it, the measurement for a change to a session's requests or timing, the documentation
     it updates, and the commit order.

   Keep the plan outside the checkout; never commit it or cite it in a commit or PR.
2. **Design review.** Review the plan, fix what the review finds, and review again, until a round finds no
   Critical, High or Medium issue.
3. **Branch and implement.** Branch from the current head of the target branch in Netatalk/netatalk: `main`, a
   stable `branch-netatalk-x-y` for a fix a stable release needs (CONTRIBUTING.md asks for an issue first, which
   you draft for your user to file, and a title tag such as `[4.6]`), or the branch of the PR the change depends
   on. Implement the plan as written, then build, format and test.
4. **Code review.** Review the branch's whole diff against the plan, fix what the review finds, and review again,
   until a code-review round finds no Critical, High or Medium issue.
5. **Push and open the PR** once your user agrees: team members push to this repository, everyone else to their
   own fork (CONTRIBUTING.md). From a fork's clone, push with `git push -u origin <branch>`: a branch made from
   `upstream/main` tracks the project, so a plain `git push` points there. Then read the PR's checks; a
   first-time contributor's runs may wait for a maintainer's approval.

In every review round:

- Any capable reviewer can run it: you, another agent or model, or a person. Rate each finding by its worst effect,
  the higher class when two fit. Critical: data loss or corruption, a security defect, a crash or hang in normal
  use. High: wrong behaviour in a supported case, a crash or hang in an edge case, a leak, a build or test failure
  on a platform CI covers, a plan that would build the wrong thing, or a breach of a policy file's rules (style
  aside) or of this file's Design section. Medium: any other defect, a missing or weak test, a decision left open,
  or misleading code, comments or documentation. Low: wording, style or a small cleanup, even where a policy file
  sets the style rule.
- Start each round by fetching the base; if it has moved, update the plan or rebase first. Check every function the
  plan or the branch changes against the OKF graph, and every claim the plan makes about it against the source.
- Fix every valid Low with a clear fix in the same round; park only theoretical Lows, Lows in code the branch does
  not change, and design choices for your user, each with its reason.
- After a code round's fixes, review the implementation's design against the plan before the next code round, and
  bring any drift to your user. The round that meets the bar is a code round.
- In the first three code rounds, a correctness defect the base tree has in a function the branch edits gets its
  own commit and a test that fails first. From the fourth on, fix only what the branch changes and list base-tree
  defects under "Not in this PR", except a leak, which this change fixes whatever its age, and a suspected
  vulnerability (see Security).
- Call an item fixed only after checking it against the diff.

## OKF knowledge graph

Netatalk publishes a knowledge graph of its sources at `https://netatalk.github.io/netatalk/okf/index.md`; read
`reading.md` there first. Use the graph on every change to find callers, dependencies and hotspots, and confirm
every conclusion in the source before acting on it.

- `reading.md`'s fetch commands assume a clone of Netatalk/netatalk. From any clone, a fork's included, take the
  bundle with a shallow, blobless, sparse clone into a private folder: about 6 MB, where the whole branch holds
  over 500 MB of CI charts. Function ids are `<path>#<name>`; this lists one function's edges:

  ```sh
  okf=$(mktemp -d) && echo "bundle folder: $okf" &&
  git clone --depth 1 --filter=blob:none --sparse --branch gh-pages https://github.com/Netatalk/netatalk.git "${okf:?}" &&
  git -C "${okf:?}" sparse-checkout set okf &&
  python3 -I -c 'import json, sys; g = json.load(sys.stdin); f = sys.argv[1]; [print(e["kind"], e["from"], "->", e["to"], e.get("via", "")) for e in g["edges"] if f in (e["from"], e["to"])]' 'etc/afpd/fork.c#afp_openfork' < "${okf:?}/okf/graph.json"
  ```

  Run the block as one script: each line runs only if the one before it succeeded, because `git -C` on a folder
  that holds no clone acts on any checkout around it. If your tool starts a new shell for each command, put the
  folder it printed in place of `${okf:?}`, and stop at the first command that fails. If your tool cannot reach
  the network, ask your user to run the block or to allow it; failing both, take callers from a search of the
  source and callees from the function's body, and say in the plan that the graph was not read.

- Run the recipes in [doc/developer/okf-knowledge-graph.md](doc/developer/okf-knowledge-graph.md) from that folder
  with `python3 -I`, and walk transitive callers there rather than by following links.
- `okf/build.md` names the commit the graph describes, and its line numbers belong to it: locate code by name. For
  a stable-branch change, confirm every edge in that branch.
- An AFP command's handler is a `table` edge from `etc/afpd/switch.c#postauth_switch` (`#preauth_switch` for the
  login commands), or, for AFP 3.x commands such as FPReadExt and FPEnumerateExt2, a `call` edge from
  `etc/afpd/auth.c#set_auth_switch`. A `dispatch` edge is a candidate set: the tables and volume options chosen at
  run time decide which function runs.
- Trust an edge that exists, never the absence of one: the graph covers only `bin`, `etc`, `include`, `libatalk`
  and `sys` (not `test/` or `contrib/`), and `use` edges cover file-scope variables, not structure fields or
  macros. Search the tree before you conclude that nothing uses something.
- Cite the source, not the graph, to a person. Never edit the bundle; lasting knowledge goes into a Doxygen comment.
  Tell your user where the graph misled you.

## Build and checks

- Build and test with `meson setup build -Dwith-tests=true`, `meson compile -C build` and `meson test -C build`.
  Run whole suites: the afpd tests run a second time with the LRU directory cache.
- `afp_spectest` (`-Dwith-testsuite=true`) tests AFP-visible behaviour against a running server. CI runs it, and
  the four `test/integration/*_test.sh` scripts, in the testsuite images of `distrib/docker/`, as
  `.github/workflows/containers.yml` shows. A PR from a fork runs none of those container jobs and no SonarQube:
  build the testsuite image from `distrib/docker/` yourself and run the suites your change touches before you
  push, as those jobs do. The spectest takes a test user and a second user (`AFP_USER`, `AFP_USER2`); give both
  one password you make up, of 8 characters or fewer, as it logs the second user in with the first user's
  password, and without the second user the tests that need one skip. The private-volume run (`PRIVATE_VOL`)
  takes the first user alone: its setup refuses a second one.
- Measure what a change does to a session with `netatalk-diag` (`contrib/bin_utils/netatalk-diag.sh`,
  netatalk-diag(8)), run as root on the server: it captures the AFP traffic and, with `-t`, times each request of
  one afpd session (CPU, sleep and wait time, CNID calls); `-t -s` counts its system calls instead. `-t` needs a
  FreeBSD or Linux server (DTrace, or bpftrace with tracefs mounted) and an afpd built with its probes
  (`-Dwith-dtrace=true`, the default; without them it traces system calls instead). Build main's afpd and the
  changed one the same way, and run them side by side.
- Format with `./contrib/scripts/codefmt.sh` (`-s c` for C only) in the formatting container that CONTRIBUTING.md
  describes, which has CI's tool versions and needs an ordinary clone; in a linked worktree, run it on a host with
  the tools `distrib/docker/codefmt.Dockerfile` installs. On a host the script adds the checkout to your global git
  config's `safe.directory` on every run. CI fails a change that the full `codefmt.sh -v` would reformat. Revert
  what it changes outside your change.
- Markdown prose lines stay within 120 columns; code blocks and tables are exempt.
- `doc/developer/*.md` and Doxygen comments build with warnings as errors
  (`-Dwith-docs=developer -Dwith-doxygen-strict=true`): never link to a heading in the same page.
- A Meson probe such as `cc.has_member()` passes `args: netatalk_common_flags`, as the `struct stat` probes do;
  without those flags a probe can pass on musl and fail on glibc.
- A USDT probe goes only in a file listed in `afpd_dtrace_sources` in `etc/afpd/meson.build`.

## Design

- Priorities, in order: correctness, simplicity, security, performance. The order ranks designs and never excuses
  a security defect. Size a change to its requirement, with no option or guard for a state that cannot arise; a
  value a client can send can always arise, so validate it (CONTRIBUTING.md). Keep one concern per PR: a side fix
  that grows beyond a commit of its own moves to its own plan and PR.
- Reuse an existing function or library API before adding one, and extract a helper rather than repeat code.
  State a design's complexity (paths, modes, thresholds, lines) beside its speed, and prefer the simplest.
- On hot paths (lookups, listings, reads, writes), make the call and handle its error: no pre-check that asks what
  the call reports, such as `stat()` before `open()`. Validating client-supplied lengths, offsets and counts is
  not such a check. Put new cost on the cold path (the rename, the delete); challenge every hot-path regression.
- AFP is round-trip-bound: state data-path costs in round trips per operation, and measure before optimizing.
- Keep `libatalk/` free of calls into `etc/` (the guide's layering recipe finds none). Meet a layering rule with a
  real abstraction or a direct call, never a one-line wrapper that passes the call on.
- Read state from its source rather than cache a flag; a flag that must exist is cleared by the change that
  invalidates it. The thread that changes shared state does what the change requires, or sets a gate others read.
- A thread you add takes its signal mask from its creator: around `pthread_create()`, block every signal but the
  synchronous SIGSEGV, SIGBUS, SIGFPE, SIGILL and SIGTRAP (the set `afp_dsi_end()` in `etc/afpd/afp_dsi.c` leaves
  deliverable) and any whose handler wakes the new thread, then restore the creator's mask. A thread that takes
  its signals with `sigwait()` keeps them blocked.
- Detect a filesystem or OS property rather than add an option an administrator can set wrong. A fix for a defect
  that every platform has works on every platform Netatalk builds on.
- New session code (afpd after login) adds no way back to root: no new `become_root()`, `seteuid(0)` or privileged
  helper. A permission failure means the user cannot see or do it: skip the entry or refuse.
- For an invalid `afp.conf` setting, afpd warns and falls back to a safe default where one exists; administrator
  commands such as `dbd` stop with an error that names the setting to fix.
- afpd adds no code to help a misbehaving client recover, as the session timeout ends it; validating requests is
  not such help. The CNID database is a rebuildable cache of the disk state, and can be rebuilt with `dbd -f`,
  though a rebuild may change existing CNIDs and break Mac aliases (dbd(1)).
- Fix a memory or resource leak in the change at hand when you find it, whatever its age, with a test that fails
  before the fix, and run the unit suite under valgrind before and after, in a Linux container or VM where your
  host has no valgrind, as CI does:
  `meson test --no-suite perl --wrapper='valgrind --leak-check=full --error-exitcode=1' -C build`. (GCC's
  AddressSanitizer stops the afpd tests, whose `LD_PRELOAD` fault injector loads ahead of its runtime.)
- A file that includes `<libgen.h>` takes bstrlib through `<atalk/bstrlib_compat.h>` (illumos declares `bgets()`).
- Release numbers, the libatalk soversion and NEWS.md are the maintainers' call: change them only when asked.

## Comments, logs and documentation

- Comments are tight and concise. They never state the obvious, or what the code after them already says: code is
  comments. A comment is for a complex or nuanced detail, or for one that depends on code elsewhere, in another
  file or a library. No comment or Doxygen text ever holds plan, commit, review or changelog prose, history, a
  TODO or a line number. Name things in words, with no codes a plan or review made up (such as `V01`); outside
  identifiers, such as SonarQube rule keys and CVE IDs, are fine.
- Every function has a Doxygen block at its definition, normally in the `.c` file: `@brief`, and `@param` for
  every parameter and `@returns` where they apply (CONTRIBUTING.md). Write one for every function you add, and for
  any function you change that has none. Every `.c` and `.h` file has a `/*! ... */` block with a bare `@file`
  and a `@brief`, placed after the licence header where the file has one.
- `//NOSONAR` goes only on a line SonarQube reported and that is correct as written; never change correct code to
  quiet the analyser. Outside the team, SonarQube's results come only after the merge (CONTRIBUTING.md).
- Log text gives the object, a short verdict, the fact, then the fix: no narrative, never a credential. A remedy in
  a message is one the user can safely carry out, never removing another user's file or process.
- A change to behaviour or an option updates the manual pages and documentation in the same PR (CONTRIBUTING.md);
  `afp.conf(5)` and the manual are for administrators, with no internals.
- Never hand-edit translations: `doc/po/*.ja.po` are the translators', and po4a generates `doc/translated/ja/`.
  Adding or deleting an English page changes its line in `doc/po4a.cfg` and, for a page of the manual, its entry
  in `manual_pages` in `doc/translated/ja/meson.build`. Discard the `doc/po/` rewrites that a
  `-Dwith-docs-l10n=true` build makes.
- A new `.c` file takes CONTRIBUTING.md's GPL v2 header. Whether and how to add a Copyright line to a file you
  change is your user's choice: ask. Never write a collective "Contributors" line, and never put a header on code
  whose licence you do not know.

## Tests

- A confirmed bug gets a test that fails before the fix and passes with it; for a bug fix, the commit's tests use
  no symbol the commit adds, so they also build against the commit before it. Never skip, mask or weaken such a
  test; when one fails on one platform, fix the code, or the test's assumption, there.
- In the spectest, `test_skipped()` marks a missing prerequisite (a second user, an AFP version, a volume option),
  never a known failure. Never delete a test without your user's agreement; fix a check that can never fail.
- A new unit test copies its neighbours: `tmpdir()` scratch paths, TAP `report()`, `skip()` and `Bail out!`, and
  explicit cleanup. `test/afpd/subtests.c` is also linked into `afpd_fuzz`, which has no fault injection.
- Add no packages to CI or test images for test scaffolding.
- Write no credential into code or tests: a unit test makes its password up at run time. Never route a repository
  secret into a Meson test's environment, which Meson writes into the `meson-logs/testlog.txt` that CI uploads. The
  password secrets in `containers.yml`'s top-level `env:` reach every step added there.
- Older-release checks go back to 4.5. A change to volume or session close, unmount, ownership or CNID state is
  also tested on a private volume, as `test/integration/private_vols_test.sh` does.

## Commits and pull requests

- Commit messages and PR titles follow CONTRIBUTING.md; in a series, the commits that remove code come first.
- Commit messages and PR text describe the problem, the change and its verification in plain engineering terms:
  no private plans, finding IDs, review rounds, or the PR's own history.
- PR descriptions are not hard-wrapped. For a fix, a good model is
  [Netatalk PR #3145](https://github.com/Netatalk/netatalk/pull/3145): root cause, blameless history, behaviour
  changes, testing, and what is not in the PR.
- A PR that depends on another open PR is stacked on it ([stacked pull requests][stacks]), and CI then runs as if
  it targeted the stack's base ([how a stack is checked][stack-rules]). Never copy another PR's commits. GitHub has
  no cross-fork stacks: from a fork, ask your user how to proceed.
- Fold each review fix into the commit it corrects, and rebase (CONTRIBUTING.md). Update the PR, once your user
  agrees, with `git push --force-with-lease --force-if-includes origin <branch>` (without `--force-if-includes`,
  a fetch since your last push lets the lease overwrite what it fetched); if the push is refused, someone else
  pushed to the branch: fetch it, look at their commit and ask your user. Never `git pull` into a rebased branch,
  which would merge the old commits back.
- Review replies are plain and short: the point first, one to three sentences on a thread. On a new contributor's
  PR, be friendly and guiding, and answer design questions with pros and cons, not a verdict.

## Security

- When you suspect a vulnerability, stop and tell your user, with the evidence. They decide whether it is reported
  through private vulnerability reporting (SECURITY.md) and who files it. Keep it out of public issues, PRs,
  commits, review comments and documentation.
- A fix for a privately reported vulnerability stays in that report's private space or waits for the maintainers'
  word: never push it to a public branch or PR first.
- A change that targets no specific vulnerability is general hardening: describe what the code does, and in every
  text give the safe practice in neutral terms, never how a setup or the old code could be abused.
- Never publish a security advisory or request a CVE; the maintainers do that.

[stacks]: https://docs.github.com/en/pull-requests/how-tos/create-pull-requests/creating-stacked-pull-requests
[stack-rules]: https://docs.github.com/en/pull-requests/reference/stacked-pull-requests

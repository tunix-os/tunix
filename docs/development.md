# Build, test and document

Run commands from the checkout on the development host. README.md lists build
prerequisites and AGENTS.md records detailed contributor rules. Build artifacts,
images, generated documentation and test logs belong under BUILD_DIR (build by
default), not in the source tree. Use 32 build jobs on the 9950X; recheck resources
and CPU topology on other hosts.

## Common commands

```sh
make -j32             # Kernel and bundled userspace prerequisites
make test             # Host policy, parser and lifetime checks
make demo             # Fresh ext2 root, BusyBox shell, production boot profile
make docs             # HTML guides plus API/source reference
```

Demo replaces its selected root image on every launch. For persistent data use
`make run ROOT_DISK=1 ROOT_IMAGE=/path/to/root.img`. Both paths retain normal
hardware discovery and admission; demo disables boot self-tests, not safety checks.
See [writable roots](writable-filesystems.md) for offline checking and shutdown.

## Documentation build

Install Doxygen (`sudo apt install doxygen` on Debian/Ubuntu), then run `make docs`
or `make doxygen`. Open build/docs/html/index.html. BUILD_DIR or DOCS_OUTPUT can
select another destination; DOXYGEN selects the executable. Graphviz is optional
and is not required by the checked-in configuration. Diagnostics are retained in
the output directory's warnings.log. No kernel build, VM or network fetch is needed.

The build includes project-owned kernel, ABI, libc, loader and service code plus
Markdown guides. Vendored upstream implementations and generated artifacts are
excluded. API extraction is intentionally broader than current comment coverage;
an indexed symbol is not a claim that every declaration has a complete contract.

The sidebar hierarchy starts at docs/index.md, with topic landing pages under
docs/guides. Each guide belongs to one topic via `@subpage`; ordinary Markdown
links provide cross-references without assigning a second parent. When adding a
guide, add its Doxygen page ID to the appropriate topic and rebuild. Use the ID
from its generated HTML filename (without `.html`); a file link can resolve
without establishing sidebar ancestry. Check the generated navigation as well
as warnings.log. Keep existing guide paths stable for header and external links.
Heading anchors use GitHub-style IDs, so Markdown section links also work in HTML.
In header comments, use `@ref` with the guide's page ID and a label: a bare `.md`
link can select Doxygen's source-file listing instead of the rendered guide.

## Validation discipline

Choose tests for the changed contract, then run VM tests sequentially. Architecture
changes require qualified hardware-wait, AUTO and masked fallback profiles. Pinned
performance VMs must not compete with builds/stress. CPUID advertisement alone is
not execution evidence; hardware reports and exact test commands live in the
AMD/Intel and subsystem guides.

For documentation-only edits, build Doxygen, inspect diagnostics and check links.
For comment/formatting changes, verify that non-comment source tokens are unchanged.
Document caller context, ownership, units, errors and invalidation where readers
need them. Avoid comments that merely repeat a function name. Keep completed
contracts in subsystem guides, dated measurements in validation reports and only
unfinished designs in plans; Git retains superseded implementation timelines.

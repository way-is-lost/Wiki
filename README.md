# Wiki Explorer

**Wiki Explorer** is an offline, GPU-accelerated desktop knowledge graph explorer, encyclopedia reader, and **Wiki Race** game built with **C++23**, **Qt 6**, **OpenGL 3.3**, and **SQLite 3 (FTS5)**.

It ingests raw MediaWiki XML dumps (`.xml` or `.xml.bz2`) via a multi-threaded offline ETL pipeline, precomputes graph analytics and 2D force-directed layouts into zero-copy memory-mapped binary files, and renders hundreds of thousands of interconnected Wikipedia articles interactively at 60 FPS.

---

## Key Features

### Interactive GPU Graph Visualization
- **OpenGL 3.3 Instanced Rendering:** Draws hundreds of thousands of nodes in a single instanced draw call using Signed Distance Field (SDF) fragment shaders, optional glow halos, and salience-scored backbone edges.
- **Global Map & Local Ego View:** Explore the full encyclopedia topology or switch into a focused **Local Ego View** (with optional live spring-physics layout) highlighting outgoing, incoming, and mutual links.
- **Multi-Mode Coloring & Filtering:** Color nodes by **Community** (Louvain + Leiden), **Primary Category** (13 domains), **Structural Class** (7 mutually exclusive classes from iterative Tarjan SCC), or **Hop Distance** (1–10 hop wavefront).
- **Precision Navigation:** Smooth zoom/pan camera animations, $O(1)$ hover/click picking via a 256×256 uniform spatial grid, and native Windows Direct Manipulation support for rail-free diagonal touchpad panning and pinch-to-zoom.

### Search, Pathfinding & Graph Analytics
- **Sub-2ms Title Search:** 4-tier in-memory search ranker supporting exact, prefix, token/subword, and Damerau-Levenshtein ($\le 2$) fuzzy matching.
- **Full-Text Search:** SQLite FTS5 (`unicode61`) with BM25 relevance ranking and automatic query sanitization.
- **Bidirectional BFS Shortest Paths:** Computes exact shortest directed hyperlink paths between any two articles, with optional disambiguation/list-page exclusions and structural unreachability explanations.
- **Hop Wavefront Explorer:** Radiates 1–10 hop rings from any selected article with top PageRank hubs per ring.

### Offline Article Reader
- Clean, themed HTML rendering with bundled **IBM Plex Sans / IBM Plex Mono** typography and **Lucide** SVG icons.
- Table of Contents (**Outline**) dropdown, clickable internal `doc://<id>` hyperlinks, back/forward history, zoom controls, in-article find bar (`Ctrl+F`), and a peer **Connections** panel.

### Built-In Wiki Race Mode
- Race from a start article to a target article using only in-article hyperlinks (the graph viewport locks during active races).
- **4 Difficulty Presets:** *Short (2–3 hops)*, *Standard (3–4 hops)*, *Deep (5–7 hops)*, and *Wildcard (4–7 hops)* with shareable deterministic seeds.
- **Guided vs. Purist Modes:** Optional target lead-paragraph clue, live **Warm/Cold** distance radar powered by precomputed Reverse BFS, hints, backtracking, and post-race visual comparison against the optimal shortest path.

### Theme System & Customization
- **12 Built-in Themes** (dark and light) synchronized across Qt QSS stylesheets, article reader CSS, tinted SVG icons, and an OpenGL `std140` Uniform Buffer Object (`ThemeBlock`).
- Full JSON import/export for custom user themes and persistent preferences via `QSettings`.

---

## Architecture

Wiki Explorer uses a two-phase architecture with a strict dependency boundary:

1. **Offline ETL (`wiki_etl`):**
   - **Pass 1:** Streams `.xml` / `.xml.bz2` dumps in bounded memory (`bzip2` + `pugixml`), discovers canonical `ns=0` articles, resolves redirect chains (up to depth 16 with cycle protection), and builds the `ns=14` category hierarchy.
   - **Pass 2:** Converts wikitext to HTML/plain text in parallel (OpenMP), resolves internal links, and writes batched transactions to `articles.db`.
   - **Stage 3:** Builds bidirectional Compressed Sparse Row (CSR) adjacency arrays, runs iterative Tarjan SCC structural classification, PageRank, deterministic Louvain + Leiden community detection, and Barnes-Hut ForceAtlas2 2D layout (with an outer ring gallery for detached islands).
   - **Stage 4:** Writes FNV-1a-checksummed `graph.bin` and `layout.bin`, and rebuilds the SQLite FTS5 index.

2. **Interactive Runtime (`wiki_app`):**
   - Zero-copy memory-maps `graph.bin` and `layout.bin` via `QFile::map` (`MappedGraphStore`), validating headers, alignment, bounds, and checksums in milliseconds.
   - Opens `articles.db` read-only (`ArticleDatabase`) for on-demand HTML retrieval and FTS5 queries.

### Repository Layout

```text
├── CMakeLists.txt          # Build configuration, FetchContent deps, targets & CTest suite
├── CMakePresets.json       # Configure, build, and test presets
├── resources/              # Bundled IBM Plex fonts, Lucide SVG icons, app logo (.qrc)
├── src/
│   ├── core/               # Pure C++23 graph engine, CSR, codecs, algorithms, title index (zero Qt/SQLite)
│   ├── storage/            # Memory-mapped binary store & SQLite 3 FTS5 database wrapper
│   ├── etl/                # Offline Wikipedia XML/BZ2 streaming & wikitext-to-HTML pipeline
│   ├── bench/              # CLI latency & budget benchmark tool (wiki_bench)
│   └── ui/                 # Qt 6 + OpenGL 3.3 desktop application (wiki_app)
│       ├── graph/          # OpenGL viewport, 256x256 spatial index, touchpad backend
│       ├── reader/         # Offline HTML article reader, TOC outline, connections
│       ├── sidebar/        # Search, leaderboard, filters, shortest paths & hop wavefront
│       ├── race/           # Wiki Race game panel, radar, hints & difficulty presets
│       ├── settings/       # Preferences persistence & live settings dialog
│       └── theme/          # 12 built-in themes, JSON themes, fonts, icons & custom widgets
└── tests/                  # 9 Catch2 v3 automated test suites
```

---

## Tech Stack

- **Language:** C++23
- **Build System:** CMake 3.25+, Ninja
- **GUI & Graphics:** Qt 6 (`Core`, `Gui`, `Widgets`, `OpenGL`, `OpenGLWidgets`, `Concurrent`, `Svg`), OpenGL 3.3 Core
- **Parallelism:** OpenMP
- **Dependencies** (automatically fetched into `build/_deps` via CMake `FetchContent`):
  - SQLite 3.50.4 (amalgamation, FTS5 enabled)
  - `pugixml` 1.16
  - `bzip2` 1.0.8
  - `nlohmann/json` 3.12.0
  - `Catch2` v3.12.0

---

## Getting Started

### Prerequisites
- A **C++23** compiler (GCC 13+, Clang 17+, or MSVC 2022+)
- **CMake 3.25+** and **Ninja**
- **Qt 6** (`Core`, `Gui`, `Widgets`, `OpenGL`, `OpenGLWidgets`, `Concurrent`, `Svg`)
- **OpenMP** *(optional, recommended for multi-threaded ETL)*

### Build

Using the portable Ninja preset (ensure `CMAKE_PREFIX_PATH` points to your Qt 6 installation if Qt is not on your default system path):

```bash
cmake --preset default-release -DCMAKE_PREFIX_PATH=/path/to/qt6
cmake --build --preset default-release
```

On Windows with Qt MinGW configured in `CMakePresets.json`:

```powershell
cmake --preset mingw-release
cmake --build --preset mingw-release
```

### Generate a Processed Dataset (`wiki_etl`)

Download a MediaWiki pages-articles dump (for example, Simple English Wikipedia `simplewiki-latest-pages-articles.xml.bz2` from [dumps.wikimedia.org](https://dumps.wikimedia.org/)) and run `wiki_etl`:

```bash
# Quick 10,000-article subset
./build/default-release/wiki_etl \
  --input data/raw/simplewiki-latest-pages-articles.xml.bz2 \
  --output-dir data/processed_10k \
  --limit 10000

# Full dump
./build/default-release/wiki_etl \
  --input data/raw/simplewiki-latest-pages-articles.xml.bz2 \
  --output-dir data/processed \
  --limit all \
  --layout-iters 150
```

**`wiki_etl` options:**
- `--input <path>` — Path to `.xml` or `.xml.bz2` dump *(required)*
- `--output-dir <dir>` — Output directory for `graph.bin`, `layout.bin`, and `articles.db` *(default: `data/processed`)*
- `--limit <N|all>` — Maximum canonical `ns=0` articles to index *(default: `all`)*
- `--threads <K>` — OpenMP worker thread count
- `--layout-iters <M>` — ForceAtlas2 iterations *(default: `150`)*
- `--seed <S>` — Deterministic PRNG seed *(default: `42`)*

### Run the Application (`wiki_app`)

```bash
# Auto-detects data/processed (or data/processed_10k)
./build/default-release/wiki_app

# Or specify a dataset directory explicitly
./build/default-release/wiki_app --data-dir data/processed_10k
```

---

## Testing & Benchmarking

Run the full Catch2 test suite (9 test executables) via CTest:

```bash
ctest --preset default-release --output-on-failure
```

Run the CLI benchmark tool against a processed dataset:

```bash
./build/default-release/wiki_bench --data-dir data/processed
```

Pass `--strict` to exit non-zero if any latency budget is exceeded.

---

## Third-Party Assets & Licenses

- **IBM Plex Sans / IBM Plex Mono:** SIL Open Font License 1.1 (`resources/fonts/OFL.txt`)
- **Lucide Icons:** ISC License (`resources/icons/LICENSE-lucide.txt`)

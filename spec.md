# Technical Specification: Interactive Encyclopedia Network Explorer & Reader

## 1. System Vision & Architectural Philosophy

This application is a native **C++20** and **Qt 6** desktop platform for exploring **Simple English Wikipedia (`simplewiki`)** as both a formatted encyclopedia reader and an interactive network visualization tool, complete with structural graph analytics, multi-hop separation search, and a **Wikipedia Race** game mode.

### Core Architectural Principles

* **Hybrid Storage ("Hot Graph in RAM, Rich Content on Disk"):** Pinning gigabytes of raw article prose in RAM is wasteful and unnecessary. Keep the graph topology, node metadata, spatial coordinates, and fast title index resident in RAM (~80–150 MB total) for microsecond traversals, while storing formatted HTML articles, infoboxes, categories, and full-text search indexes in an on-disk **SQLite (FTS5)** database queried on demand.
* **Offline Preprocessing vs. Instant Runtime:** The desktop GUI must never parse raw Wikipedia XML dumps at launch. An offline preprocessing pipeline transforms the raw dump once into compact binary graph artifacts and a populated SQLite database so the GUI launches in under one second.
* **Sensible Dependencies, High-Value Custom Code:** Use proven libraries where commodity infrastructure excels (SQLite FTS5 for full-text body search, `pugixml` / existing wikitext extractors for XML/MediaWiki parsing, Qt 6 for UI and OpenGL), and write clean, custom C++20 for the domain-specific graph engine, pathfinding, structural node classification, and GPU point-cloud renderer.
* **Hardware & Thermal Discipline:** The runtime app must run smoothly at 60 FPS on standard laptops without maxing out CPU cores or spinning fans. Heavy global layout computations run offline once; runtime rendering uses hardware-accelerated GPU instancing (`QOpenGLWidget`).



---

## 2. System Architecture & Data Flow

```text
[simplewiki-latest-pages-articles.xml.bz2]
                   │
                   ▼  (Run Once: Offline ETL & Analytics Pipeline)
┌─────────────────────────────────────────────────────────────────────┐
│ 1. Stream XML (<ns>0</ns>) & Resolve #REDIRECT Chains               │
│ 2. Classify Structural Nodes (Orphans, Dead-Ends, Tarjan SCCs)      │
│ 3. Clean Wikitext -> Formatted HTML + Categories -> SQLite (FTS5)   │
│ 4. Compute PageRank, Louvain/Leiden Communities & 2D (x,y) Layout   │
└──────────────────┬───────────────────────────────┬──────────────────┘
                   │                               │
                   ▼                               ▼
      [graph.bin / layout.bin]               [articles.db]
      (Memory-Mapped into RAM)            (SQLite + FTS5 on Disk)
                   │                               │
                   └───────────────┬───────────────┘
                                   ▼
┌─────────────────────────────────────────────────────────────────────┐
│                 Runtime Qt 6 Desktop Application                    │
│  ┌─────────────────────┐  ┌──────────────────┐  ┌────────────────┐  │
│  │ Search, Analytics & │  │ GPU Cosmic Graph │  │ Formatted Wiki │  │
│  │ Game Control Panel  │◄►│ Viewport (OpenGL)│◄►│ Article Reader │  │
│  └─────────────────────┘  └──────────────────┘  └────────────────┘  │
└─────────────────────────────────────────────────────────────────────┘

```

---

## 3. Dataset, ETL Pipeline & Critical Safeguards

### Source Dataset

* **Primary Target:** Simple English Wikipedia current-pages dump (`simplewiki-latest-pages-articles.xml.bz2`, ~340–370 MB compressed, ~287,000 main-namespace articles).
* **Subset Testing Flag:** The ETL pipeline must support a `--limit N` argument (e.g., `10000`, `50000`, `all`) so developers can rebuild the full pipeline in seconds while iterating on UI and formatting.

### Mandatory ETL Safeguards (Preventing Downstream Failures)

1. **Strict Namespace Filtering:** Retain only `<ns>0</ns>` articles. Discard Talk, User, File, Template, and Help pages.
2. **Redirect Resolution *Before* Self-Loop Pruning:**
* Build a complete map of `#REDIRECT` pages (`alias_title -> canonical_doc_id`) without assigning `doc_id`s to redirect stubs.
* When parsing an article's outgoing `[[Target|Label]]` links, resolve `Target` through the redirect map. If an article contains raw outgoing links, but **every single resolved target** maps back to its own `doc_id`, flag the node as a `DisguisedDeadEnd` (or `DisguisedDeadEndOrphan` if incoming degree is `0`) *before* discarding self-loops and duplicate `(u, v)` edges.


3. **Strip Footer Navboxes, References & External Links:**
* Do not extract links from `== References ==`, `== External links ==`, `== See also ==`, or bottom navigation templates. Navboxes (e.g., templates linking all 200 countries) create artificial cliques that collapse shortest paths and trivialize **Wikipedia Race** gameplay.


4. **Flag Disambiguation & List Super-Hubs:**
* Detect and flag disambiguation pages and `"List of ..."` index pages via a node bitmask (`is_disambiguation`, `is_list_page`) so they can be excluded as start/target endpoints in Wikipedia Race and optionally filtered during pathfinding.


5. **Future-Proof Integer Sizing:**
* Use `uint32_t` for `doc_id` and CSR edge offsets, and `uint64_t` for database/file byte offsets so the exact binary schema can ingest full English Wikipedia (`enwiki`) later without structural changes.



### Storage Schema

* **In-RAM Graph & Layout Binary (`graph.bin` / `layout.bin`):**
* **Forward CSR (`out_row_ptr`, `out_col_idx`):** $O(1)$ access to all articles linked *by* node `u`.
* **Reverse CSR (`in_row_ptr`, `in_col_idx`):** $O(1)$ access to all articles that link *to* node `v` ("What links here"), derived automatically during ETL by transposing `(u, v)` edges.
* **Flat Node Metadata Table (indexed by `doc_id`):** `in_degree`, `out_degree`, `pagerank_score`, `community_id`, `primary_category_id`, `structural_class` enum, `flags` bitmask, and precomputed 2D coordinates `(float x, float y)`.
* **In-RAM Title Index:** Compact normalized title table supporting sub-millisecond prefix and fuzzy lookups.


* **On-Disk Content Store (`articles.db` — SQLite 3 + FTS5):**
* `articles` table: `doc_id` (Primary Key), `title`, `html_body` (cleaned headings, paragraphs, infoboxes, tables, and internal links rewritten to `doc://<id>`), `toc_json` (extracted section headers), `categories_json` (all SimpleWiki categories attached to the page).
* `articles_fts` virtual table (FTS5): Indexes `title` and plain text for ranked full-text body search.



---

## 4. Core Functional Requirements

### 4.1 Formatted Article Reader & Link Inspector

* **Rich Typography & Layout:** Render cleaned article HTML in a dedicated reader pane featuring a collapsible Table of Contents sidebar, structured Infobox styling, and clean multi-paragraph readability.


* **Seamless Navigation:** Clicking any internal link (`doc://<id>`) loads the target article, pushes to a **Back / Forward** navigation stack, and synchronizes selection with the graph viewport.
* **Bidirectional Link Lists:**
* **Outgoing Links:** Accessible directly inside the article body and in a structured sidebar list.
* **Incoming Links ("Referenced By"):** A dedicated list displaying all articles that link to the currently selected article.


* **Most Linked Leaderboard:** A sortable/filterable global ranking of articles ordered by incoming link count (and optionally PageRank), allowing instant inspection of major graph hubs.

### 4.2 Search & Autocomplete

* **Instant Title Search (`< 2 ms`):** Typing in the search bar triggers live suggestions combining **prefix matching**, **token/subword matching**, and **edit-distance typo tolerance**, ranked by incoming link count / PageRank so notable articles appear first.
* **Full-Text Body Search:** Submitting a multi-word query searches article contents via SQLite FTS5 (`bm25()`) when the user wants content matches rather than exact title navigation.
* **Extensible Ranking Interface:** Abstract the autocomplete/suggestion provider behind a clean C++ interface (`ISearchRanker`) so deterministic prefix/fuzzy ranking works out of the box today while leaving the door open to plug in semantic embeddings or learned ranking models later.

### 4.3 Graph Analytics & Structural Node Classifications

Every article in the corpus must be classified into one of seven mutually exclusive structural categories during offline preprocessing:

| Classification | Exact Graph Definition |
| --- | --- |
| **`Normal`** | Belongs to the main connected network with $\ge 1$ incoming link from outside an isolated group and $\ge 1$ valid outgoing link to another article. |
| **`Orphan`** | `in_degree == 0` and `out_degree >= 1` (no other article links to it, but it links outward). |
| **`DeadEnd`** | `in_degree >= 1` and `out_degree == 0` (reachable from other articles, but has no outgoing links). |
| **`DeadEndOrphan`** | `in_degree == 0` and `out_degree == 0` (completely isolated single vertex). |
| **`OrphanGroup`** | Member of a connected subgraph of size $> 1$ (detected via **Tarjan's Strongly Connected Components**) where articles link to each other, but the entire group has `0` incoming links from outside the group. |
| **`DisguisedDeadEnd`** | `in_degree >= 1`, contained raw `[[links]]` in wikitext, but every resolved target redirects back to itself (effective `out_degree == 0`). |
| **`DisguisedDeadEndOrphan`** | `in_degree == 0` and every raw outgoing link redirects back to itself. |

* **Filtering & Highlighting:** Users must be able to highlight any individual structural class, combine toggles (e.g., show only `OrphanGroup` + `DisguisedDeadEnd`), or isolate the `Normal` main component.
* **Categories & Communities:**
* Support coloring nodes by **algorithmic community detection** (Louvain/Leiden modularity clusters) *or* by mapped top-level **SimpleWiki categories** (`Category:Contents`), alongside a category filter dropdown so users can highlight or isolate specific subject areas.




* **Shortest Path & Degrees of Separation (`1` to `10`):**
* **Pairwise Shortest Path:** Compute the exact minimum link path between any two articles `A` and `B` using **Bidirectional BFS** over the forward and reverse CSR arrays, reporting hop count or unreachable status (with structural explanation if `B` is an orphan or `A` is a dead end).
* **1–10 Hop Separation Explorer:** Given a selected article `S`, run a bounded BFS wavefront up to depth `10` (executed asynchronously on a background worker thread). Display a **hop distribution summary** (`Hop 1` through `Hop 10` article counts), color-code the concentric shells on the graph viewport, and display the top-ranked (by incoming links) articles for any selected hop depth without freezing the UI with hundreds of thousands of list rows.



### 4.4 Interactive GPU Graph Visualization (`QOpenGLWidget`)

* **Cosmic Point-Cloud & Subgraph Rendering:** Render all ~287,000 nodes smoothly at 60 FPS using instanced GPU rendering.


* **Spatial Layout Safeguard:** Precompute global 2D `(x, y)` coordinates offline on the **Largest Connected Component** (e.g., via ForceAtlas2 or UMAP) so topic clusters form cohesive regions. Place `DeadEndOrphan` nodes and isolated `OrphanGroup` clusters into a clean, structured outer ring or side gallery so disconnected islands do not compress the main graph into a microscopic dot.


* **Edge Overdraw Safeguard:** Never render all ~5,000,000 edges simultaneously at macro zoom. Render **nodes only** at macro zoom, and dynamically draw directed edges (color-coded to distinguish **Outgoing**, **Incoming**, and **Mutual** links) for:
1. The currently selected node's 1-hop neighborhood,
2. Any active Shortest Path corridor, or
3. Local clusters when zoomed past a configurable zoom threshold.


* **Visual Controls:**
* **Node Sizing Toggle:** Switch seamlessly between **Degree/PageRank-scaled node radii** and **Uniform node size** (all nodes rendered at identical radius).


* **Color Mode Toggle:** Color by Community Cluster, SimpleWiki Top-Level Category, Structural Classification, or Hop Distance from selected node.
* **Interactions:** Smooth pan/zoom, click-to-select node (opens article + highlights 1-hop links), hover tooltip (title, in/out degree, structural class, community/category).



### 4.5 Wikipedia Race Game Mode

* **Gameplay Loop:**
* Generate a solvable `(Start Article, Target Article)` pair—either randomly or from a deterministic shareable **Seed**—strictly filtering out orphans, dead ends, and disambiguation/list super-hubs.
* Compute the optimal path length (`Par`) upfront using Bidirectional BFS.
* Lock the global search bar and graph pathfinder during active play; the player navigates solely by clicking hyperlinks inside the formatted article reader.
* Track **Click Count**, **Elapsed Time**, and **Visited Trail**. Upon reaching the target, display player score vs. `Par` and render both the player's trail and the optimal shortest path side-by-side on the graph viewport.



---

## 5. UI/UX & Theme Architecture

### Workspace Layout

* **Multi-Pane Dockable/Splitter Layout:** Inspired by modern network analysis tools and dark/light encyclopedia interfaces, combining a collapsible left control/search/analytics sidebar, a central interactive GPU graph canvas, and a right-hand formatted article reader.


* **Mode Switcher:** Clean top toolbar switching between **Explore Mode** (full search, graph analytics, separation explorer) and **Wikipedia Race Mode** (focused reader + timer/click HUD + post-game path comparison).

### Strict Theme Engine (Zero Hardcoded Colors)

* **Centralized `ThemePalette`:** Every color in the application (window backgrounds, elevated cards, borders, primary/secondary text, link accents, graph canvas background, node highlights, outgoing/incoming/path edge colors) must be defined in a single `ThemePalette` data structure.
* **No Hardcoded Hex Values in Widgets or Shaders:** Widgets receive styling exclusively through a parameterized Qt StyleSheet (`.qss`) template generated from the active `ThemePalette`, and OpenGL shaders receive palette colors via uniform buffers.
* **Built-In Themes (Plus JSON Theme Extensibility):**
1. **Obsidian Dark** (deep charcoal/black canvas suited for glowing network clusters)


2. **Crisp Daylight** (clean neutral light theme)
3. **Cool Arctic** (bluish-white tinted light theme)
4. **Warm Alabaster** (reddish-white / warm rose-tinted light theme)



---

## 6. Performance Targets & Hardware Constraints

| Operation | Execution Budget | Execution Model |
| --- | --- | --- |
| **Application Startup (Load `graph.bin`, `layout.bin`, `articles.db`)** | `< 1.0 s` | Memory-mapped binary load + SQLite connection |
| **Runtime RAM Footprint (Full SimpleWiki ~287k nodes)** | `< 300 MB` | Hot CSR + metadata in RAM; article HTML on disk |
| **Graph Viewport Pan / Zoom / Hover** | `60 FPS` (`< 16 ms`/frame) | GPU instanced point-cloud rendering (`QOpenGLWidget`) |
| **Autocomplete Keystroke Response** | `< 2 ms` | In-RAM prefix/fuzzy lookup |
| **Bidirectional Shortest Path Query** | `< 5 ms` | In-RAM forward/reverse CSR traversal |
| **1–10 Hop Separation Wavefront** | `< 25 ms` | Async `QtConcurrent` task over flat `uint8_t` distance array |
| **Thermal / Acoustic Profile** | Silent fans at idle/pan | Zero continuous CPU physics loops on full graph |

---

## 7. Code Quality & Dependency Guidelines

* **Sensible Dependencies:**
* **Runtime:** C++20 standard library, Qt 6 (`Widgets`, `OpenGLWidgets`, `Concurrent`), SQLite 3 (with FTS5 enabled).
* **Offline ETL:** `pugixml` (streaming XML extraction) plus either a lightweight C++ wikitext converter or a standalone offline Python/Rust preprocessing script (`mwparserfromhell` / `igraph` / `leidenalg`) to produce `articles.db`, `graph.bin`, and `layout.bin`.


* **Code Quality Standards:**
* Keep core graph algorithms, data structures, storage access, and UI rendering strictly decoupled—graph/search modules must have zero dependency on `QtWidgets` or OpenGL headers.
* Write clear, readable, idiomatic C++20 (`std::span`, `std::string_view`, RAII, `const`-correctness) with concise, meaningful comments explaining non-obvious algorithmic invariants (such as redirect resolution order or Bidirectional BFS frontier balancing) rather than narrating obvious syntax.
* Include automated unit tests for CSR edge transposition, Bidirectional vs. Unidirectional BFS equivalence, and all 7 structural node classifications on synthetic miniature graphs.



---

## 8. Optimizations & Open Extension Doors

* **Precomputed Node Embeddings / Semantic Autocomplete Hook:** Keep `ISearchRanker` decoupled so a quantized sentence-embedding index (e.g., ONNX Runtime or `llama.cpp` embeddings) can be added later for semantic "concept autocomplete" without touching UI code.
* **Local Subgraph Physics Mode (Optional):** While the global 287k-node map uses static offline coordinates to protect battery and thermals, an optional **"Local Ego-Spring Mode"** can run live force-directed layout physics exclusively on a small 1-hop/2-hop neighborhood (`<= 150` nodes).
* **Drop-In `enwiki` Scaling:** Because `doc_id` is 32-bit, file offsets are 64-bit, and article bodies live in SQLite rather than RAM, scaling from SimpleWiki (~287k articles) to full English Wikipedia (~7.2M articles) only requires re-running the offline ETL pipeline and upgrading RAM budget to ~2.5–3 GB for the larger CSR graph.

---

## 9. Ambiguities, Missing Decisions & Pre-Implementation Planning Gate

**Instruction to Developer / Implementing Agent:** Do **not** jump straight into generating full application source code. Before writing implementation files, review the open decisions below, confirm choices (or propose concrete defaults), and produce a brief architectural execution plan covering module boundaries and binary/database schemas:

1. **Offline Layout & Community Tooling Choice:** Should the offline 2D layout (`layout.bin`) and Louvain/Leiden community clustering be generated by a self-contained C++ ETL executable, or via a one-time Python preprocessing script (`igraph` / `leidenalg` + `ForceAtlas2` / `UMAP`) that outputs the exact same binary artifacts for the C++ Qt app? *(A Python offline ETL script dramatically reduces mediawiki parsing and layout algorithm implementation time while keeping the runtime 100% pure C++/Qt.)*
2. **SimpleWiki Category Mapping Granularity:** SimpleWiki articles often belong to multiple leaf categories. Should each node store a single "primary top-level category" mapped by traversing up to `Category:Contents` (for single-color category mode), while storing all raw categories in SQLite for multi-tag filtering?
3. **Wikitext Rendering Fidelity:** Should the ETL convert wikitext into clean semantic HTML rendered via `QTextBrowser` (fast, lightweight, low RAM) or `QWebEngineView` (Chromium-based, heavier RAM footprint but supports complex CSS/JS)?
4. **Local Subgraph View Behavior:** When clicking an article on the global 287k-node cosmic map, should the viewport zoom into that node's location on the global map and overlay its 1-hop edges, or switch into an isolated radial/ego-centric view (or offer a toggle between both)?
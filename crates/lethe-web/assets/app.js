// Progressive-enhancement search UI.
// Without JS, the form falls back to server-rendered /search.
(() => {
    "use strict";

    const form = document.getElementById("search-form");
    const input = document.getElementById("q");
    const results = document.getElementById("results");
    const statusEl = document.getElementById("status");
    const paginationEl = document.getElementById("pagination");
    if (!form || !input || !results) return;

    let source = null;
    let currentQuery = input.value.trim();
    let currentPage = 1;

    function el(tag, className, text) {
        const node = document.createElement(tag);
        if (className) node.className = className;
        if (text != null) node.textContent = text;
        return node;
    }

    function safeHref(raw) {
        if (!raw) return "#";
        try {
            const parsed = new URL(raw, window.location.origin);
            return parsed.protocol === "http:" || parsed.protocol === "https:"
                ? parsed.href
                : "#";
        } catch {
            return "#";
        }
    }

    function link(href, text) {
        const a = el("a", "title", text || href);
        a.href = safeHref(href);
        a.target = "_blank";
        a.rel = "noreferrer noopener";
        return a;
    }

    function renderFinal(outcome) {
        results.replaceChildren();
        const list = el("ol", "results-list");
        for (const hit of outcome.hits || []) {
            const item = el("li", "result");
            const shownUrl = hit.display_url || hit.url;
            item.append(link(shownUrl, hit.title || shownUrl));
            item.append(el("cite", null, shownUrl));
            item.append(el("p", "snippet", hit.snippet));
            if (hit.sources && hit.sources.length) {
                item.append(
                    el(
                        "div",
                        "sources",
                        hit.sources.map((s) => s.engine).join(" · ")
                    )
                );
            }
            list.append(item);
        }
        results.append(list);
        const suffix = outcome.cached ? " (cached)" : "";
        const blocked =
            outcome.ads_blocked && outcome.ads_blocked > 0
                ? " · " + outcome.ads_blocked + " ads blocked"
                : "";
        statusEl.textContent =
            (outcome.hits ? outcome.hits.length : 0) +
            " results in " +
            outcome.elapsed_ms +
            " ms" +
            suffix +
            blocked;
        renderPagination((outcome.hits || []).length > 0);
    }

    function renderPagination(hasHits) {
        if (!paginationEl) return;
        paginationEl.replaceChildren();
        if (currentPage > 1) {
            const prev = el("button", "page-link", "Previous");
            prev.type = "button";
            prev.addEventListener("click", () => start(currentQuery, currentPage - 1));
            paginationEl.append(prev);
        }
        paginationEl.append(el("span", "page-current", "Page " + currentPage));
        if (hasHits) {
            const next = el("button", "page-link", "Next");
            next.type = "button";
            next.addEventListener("click", () => start(currentQuery, currentPage + 1));
            paginationEl.append(next);
        }
    }

    function renderPartial(engine, hits, elapsed) {
        const section = el("section", "engine-block");
        section.append(el("h2", null, engine + " · " + hits.length + " · " + elapsed + " ms"));
        const list = el("ul", "raw-list");
        for (const hit of hits) {
            const item = el("li");
            item.append(link(hit.url, hit.title || hit.url));
            list.append(item);
        }
        section.append(list);
        results.append(section);
    }

    function start(query, page) {
        if (source) source.close();
        currentQuery = query;
        currentPage = Math.max(1, page || 1);
        results.replaceChildren();
        if (paginationEl) paginationEl.replaceChildren();
        statusEl.textContent = "Searching…";

        source = new EventSource(
            "/api/search/stream?q=" +
                encodeURIComponent(query) +
                "&page=" +
                encodeURIComponent(currentPage)
        );

        source.addEventListener("start", (evt) => {
            const data = JSON.parse(evt.data);
            if (data.cached) {
                statusEl.textContent = "Cached results";
            } else {
                statusEl.textContent =
                    "Querying " + data.engines.length + " engine(s)…";
            }
        });

        source.addEventListener("partial", (evt) => {
            const data = JSON.parse(evt.data);
            renderPartial(data.engine, data.hits || [], data.elapsed_ms);
        });

        source.addEventListener("engine_error", (evt) => {
            const data = JSON.parse(evt.data);
            const note = el(
                "p",
                "notice",
                "Engine " + data.engine + " unavailable: " + data.message
            );
            results.append(note);
        });

        source.addEventListener("final", (evt) => {
            const data = JSON.parse(evt.data);
            renderFinal(data.outcome);
        });

        source.addEventListener("done", () => {
            if (source) source.close();
            source = null;
        });

        // Built-in connection error (not our server-side "engine_error").
        source.onerror = () => {
            if (source) source.close();
            source = null;
            if (!results.childElementCount) {
                statusEl.textContent = "Connection closed.";
            }
        };
    }

    form.addEventListener("submit", (evt) => {
        const query = input.value.trim();
        if (!query) return;
        evt.preventDefault();
        start(query, 1);
    });
})();

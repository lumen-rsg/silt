(function () {
  "use strict";

  const tbody = document.getElementById("pkg-tbody");
  const searchInput = document.getElementById("pkg-search");
  const matchCountEl = document.getElementById("pkg-match-count");
  const statusBadge = document.getElementById("pkg-status-badge");
  const metricCount = document.getElementById("metric-count");
  const metricSize = document.getElementById("metric-size");
  const metricFiles = document.getElementById("metric-files");
  const metricStatus = document.getElementById("metric-status");
  const pubKeyBox = document.getElementById("pub-key-box");

  let allPackages = [];
  let openPkgName = null;

  function formatBytes(bytes) {
    if (typeof bytes !== "number" || Number.isNaN(bytes)) return "—";
    if (bytes < 1024) return bytes + " B";
    if (bytes < 1024 * 1024) return (bytes / 1024).toFixed(1) + " KiB";
    return (bytes / (1024 * 1024)).toFixed(2) + " MiB";
  }

  function el(tag, className, text) {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (text !== undefined && text !== null) node.textContent = String(text);
    return node;
  }

  function copyText(text, statusNode) {
    if (!navigator.clipboard) {
      statusNode.textContent = "Clipboard unavailable";
      return;
    }
    navigator.clipboard.writeText(text).then(
      function () {
        statusNode.textContent = "Copied";
        setTimeout(function () {
          statusNode.textContent = "";
        }, 1800);
      },
      function () {
        statusNode.textContent = "Copy failed";
      }
    );
  }

  function buildDetailRow(pkg) {
    const tr = el("tr", "detail-row");
    const td = el("td");
    td.colSpan = 6;

    const grid = el("div", "detail-grid");
    const left = el("div");
    const dl = el("dl", "detail-meta");

    const addMeta = function (label, value, isMono) {
      dl.appendChild(el("dt", "", label));
      dl.appendChild(el("dd", isMono ? "mono" : "", value || "—"));
    };

    addMeta("Package", pkg.name + " " + pkg.version + "-" + pkg.release + " (" + (pkg.arch || "aarch64") + ")");
    addMeta("Provides", (pkg.provides && pkg.provides.length) ? pkg.provides.join(", ") : "—", true);
    addMeta("Requires", (pkg.requires && pkg.requires.length) ? pkg.requires.join(", ") : "none", true);
    addMeta("Conflicts", (pkg.conflicts && pkg.conflicts.length) ? pkg.conflicts.join(", ") : "none", true);
    addMeta("Archive SHA-256", pkg.pkg_sha256 || "—", true);
    addMeta("Sizes", "Compressed " + formatBytes(pkg.comp_size) + " · Uncompressed " + formatBytes(pkg.raw_size));

    left.appendChild(dl);

    const bar = el("div", "detail-bar");
    const dlLink = el("a", "button", "Download .spkg");
    dlLink.href = "/aarch64/" + encodeURIComponent(pkg.filename);
    dlLink.setAttribute("download", pkg.filename);
    bar.appendChild(dlLink);

    const copyStatus = el("span", "copy-status");
    const copyShaBtn = el("button", "quiet", "Copy SHA-256");
    copyShaBtn.type = "button";
    copyShaBtn.addEventListener("click", function () {
      copyText(pkg.pkg_sha256 || "", copyStatus);
    });
    bar.appendChild(copyShaBtn);

    const copyCmdBtn = el("button", "quiet", "Copy install cmd");
    copyCmdBtn.type = "button";
    copyCmdBtn.addEventListener("click", function () {
      copyText("pkg install " + pkg.filename, copyStatus);
    });
    bar.appendChild(copyCmdBtn);
    bar.appendChild(copyStatus);

    left.appendChild(bar);

    const right = el("div");
    right.appendChild(el("dt", "eyebrow", "Files (" + (pkg.files ? pkg.files.length : 0) + ")"));
    const flist = el("ul", "file-list");
    (pkg.files || []).forEach(function (f) {
      const li = el("li");
      li.appendChild(el("span", "mono", f.path));
      li.appendChild(el("span", "pkg-size", formatBytes(f.size)));
      flist.appendChild(li);
    });
    if (!pkg.files || pkg.files.length === 0) {
      flist.appendChild(el("li", "", "No files recorded"));
    }
    right.appendChild(flist);

    grid.appendChild(left);
    grid.appendChild(right);
    td.appendChild(grid);
    tr.appendChild(td);
    return tr;
  }

  function matchesQuery(pkg, q) {
    if (!q) return true;
    const hay = [
      pkg.name,
      pkg.version,
      pkg.summary,
      pkg.license,
      (pkg.provides || []).join(" "),
      (pkg.requires || []).join(" "),
      (pkg.files || []).map(function (f) { return f.path; }).join(" "),
    ]
      .join(" ")
      .toLowerCase();
    return hay.indexOf(q) !== -1;
  }

  function renderTable() {
    const q = (searchInput.value || "").trim().toLowerCase();
    const filtered = allPackages.filter(function (p) {
      return matchesQuery(p, q);
    });

    matchCountEl.textContent = filtered.length + " of " + allPackages.length + " shown";
    tbody.textContent = "";

    if (filtered.length === 0) {
      const tr = el("tr");
      const td = el("td", "hint", "No packages match your filter.");
      td.colSpan = 6;
      tr.appendChild(td);
      tbody.appendChild(tr);
      return;
    }

    filtered.forEach(function (pkg) {
      const tr = el("tr", "pkg-row");
      const tdName = el("td", "pkg-name", pkg.name);
      const tdVer = el("td", "pkg-ver", pkg.version + "-" + pkg.release);
      const tdSum = el("td", "", pkg.summary || "—");
      const tdLic = el("td");
      tdLic.appendChild(el("span", "badge", pkg.license || "—"));
      const tdSize = el("td", "pkg-size", formatBytes(pkg.comp_size));
      const tdAct = el("td");
      const actWrap = el("div", "pkg-actions");

      const isOpen = openPkgName === pkg.name;
      const toggleBtn = el("button", "quiet", isOpen ? "Hide" : "Details");
      toggleBtn.type = "button";
      toggleBtn.setAttribute("aria-expanded", isOpen ? "true" : "false");
      toggleBtn.addEventListener("click", function () {
        openPkgName = isOpen ? null : pkg.name;
        renderTable();
      });

      const dlBtn = el("a", "quiet", ".spkg");
      dlBtn.href = "/aarch64/" + encodeURIComponent(pkg.filename);
      dlBtn.setAttribute("download", pkg.filename);

      actWrap.appendChild(toggleBtn);
      actWrap.appendChild(dlBtn);
      tdAct.appendChild(actWrap);

      tr.appendChild(tdName);
      tr.appendChild(tdVer);
      tr.appendChild(tdSum);
      tr.appendChild(tdLic);
      tr.appendChild(tdSize);
      tr.appendChild(tdAct);
      tbody.appendChild(tr);

      if (isOpen) {
        tbody.appendChild(buildDetailRow(pkg));
      }
    });
  }

  searchInput.addEventListener("input", renderTable);

  fetch("/aarch64/index.json")
    .then(function (r) {
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    })
    .then(function (data) {
      allPackages = (data && Array.isArray(data.packages)) ? data.packages : [];
      const totalBytes = allPackages.reduce(function (acc, p) {
        return acc + (p.comp_size || 0);
      }, 0);
      const totalFiles = allPackages.reduce(function (acc, p) {
        return acc + (p.files ? p.files.length : 0);
      }, 0);

      metricCount.textContent = String(allPackages.length);
      metricSize.textContent = formatBytes(totalBytes);
      metricFiles.textContent = String(totalFiles);
      metricStatus.textContent = "index.json.sig published";
      statusBadge.textContent = "Online";
      statusBadge.className = "badge ready";
      renderTable();
    })
    .catch(function (err) {
      statusBadge.textContent = "Unavailable";
      statusBadge.className = "badge bad";
      metricStatus.textContent = String(err);
      tbody.textContent = "";
      const tr = el("tr");
      const td = el("td", "hint", "Could not load /aarch64/index.json.");
      td.colSpan = 6;
      tr.appendChild(td);
      tbody.appendChild(tr);
    });

  fetch("/keys.pub")
    .then(function (r) {
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.text();
    })
    .then(function (txt) {
      pubKeyBox.textContent = txt.trim();
    })
    .catch(function () {
      pubKeyBox.textContent = "Could not load /keys.pub";
    });
})();

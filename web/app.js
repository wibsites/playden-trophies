/* Playden Trophies SPA - ES2018 compatible (PS5 WebKit + Mobile, Zero External Deps) */
(function () {
  "use strict";

  /* =========================================================================
   * Inline SVG Trophy Icons (Platinum / Gold / Silver / Bronze)
   * ========================================================================= */
  var GRADE_COLORS = {
    platinum: { main: "#cce7ff", dark: "#6da9e8", rim: "#ffffff", label: "بلاتيني" },
    gold:     { main: "#ffd86b", dark: "#c98b18", rim: "#fff1ba", label: "ذهبي" },
    silver:   { main: "#e3eaf5", dark: "#8c9ab0", rim: "#ffffff", label: "فضي" },
    bronze:   { main: "#e5a373", dark: "#8f4e25", rim: "#f8cfb0", label: "برونزي" }
  };

  function trophySvg(grade) {
    var c = GRADE_COLORS[grade] || GRADE_COLORS.bronze;
    return (
      '<svg viewBox="0 0 32 32" aria-hidden="true">' +
      '<path d="M8 5h16v6c0 5-3.4 8.6-8 9.2-4.6-.6-8-4.2-8-9.2V5z" fill="' + c.main + '" stroke="' + c.rim + '" stroke-width="1.2"/>' +
      '<path d="M8 7H4.5c0 4 1.6 6.8 4.4 7.5M24 7h3.5c0 4-1.6 6.8-4.4 7.5" fill="none" stroke="' + c.main + '" stroke-width="2" stroke-linecap="round"/>' +
      '<rect x="14" y="19.5" width="4" height="5" fill="' + c.dark + '"/>' +
      '<rect x="10" y="24" width="12" height="2.4" rx="1" fill="' + c.main + '"/>' +
      '<rect x="8" y="26.4" width="16" height="2.6" rx="1" fill="' + c.dark + '"/>' +
      '</svg>'
    );
  }

  function hydrateStaticIcons() {
    var nodes = document.querySelectorAll(".trophy-ico[data-grade]");
    for (var i = 0; i < nodes.length; i++) {
      var g = nodes[i].getAttribute("data-grade");
      nodes[i].innerHTML = trophySvg(g);
    }
  }

  /* =========================================================================
   * Pure JS Offline QR Code Generator (Version 1-4, Byte Mode, ECL L, Mask 0)
   * Generates real scannable QR codes for http://<LAN_IP>:8190/ with 0 CDNs.
   * ========================================================================= */
  var QR = (function () {
    var GF_EXP = new Array(512);
    var GF_LOG = new Array(256);
    (function initGF() {
      var x = 1;
      for (var i = 0; i < 255; i++) {
        GF_EXP[i] = x;
        GF_LOG[x] = i;
        x = (x << 1) ^ (x >= 128 ? 0x11d : 0);
      }
      for (var j = 255; j < 512; j++) {
        GF_EXP[j] = GF_EXP[j - 255];
      }
    })();

    function gfMul(a, b) {
      if (a === 0 || b === 0) return 0;
      return GF_EXP[GF_LOG[a] + GF_LOG[b]];
    }

    function rsPoly(ecLen) {
      var p = [1];
      for (var i = 0; i < ecLen; i++) {
        var next = new Array(p.length + 1);
        for (var k = 0; k < next.length; k++) next[k] = 0;
        var factor = GF_EXP[i];
        for (var j = 0; j < p.length; j++) {
          next[j] ^= p[j];
          next[j + 1] ^= gfMul(p[j], factor);
        }
        p = next;
      }
      return p;
    }

    function rsRemainder(data, ecLen) {
      var poly = rsPoly(ecLen);
      var msg = data.slice();
      for (var z = 0; z < ecLen; z++) msg.push(0);
      for (var i = 0; i < data.length; i++) {
        var coef = msg[i];
        if (coef !== 0) {
          for (var j = 1; j < poly.length; j++) {
            msg[i + j] ^= gfMul(poly[j], coef);
          }
        }
      }
      return msg.slice(data.length);
    }

    /* Version specs (ECL L, single RS block): [version, size, dataBytes, ecBytes, alignPos] */
    var SPECS = [
      { ver: 1, size: 21, data: 19, ec: 7,  align: [] },
      { ver: 2, size: 25, data: 34, ec: 10, align: [18] },
      { ver: 3, size: 29, data: 55, ec: 15, align: [22] },
      { ver: 4, size: 33, data: 80, ec: 20, align: [26] },
      { ver: 5, size: 37, data: 108, ec: 26, align: [30] }
    ];

    function utf8Bytes(str) {
      var out = [];
      for (var i = 0; i < str.length; i++) {
        var c = str.charCodeAt(i);
        if (c < 0x80) out.push(c);
        else if (c < 0x800) { out.push(0xc0 | (c >> 6)); out.push(0x80 | (c & 0x3f)); }
        else { out.push(0xe0 | (c >> 12)); out.push(0x80 | ((c >> 6) & 0x3f)); out.push(0x80 | (c & 0x3f)); }
      }
      return out;
    }

    function buildMatrix(text) {
      var bytes = utf8Bytes(text);
      var spec = SPECS[SPECS.length - 1];
      for (var s = 0; s < SPECS.length; s++) {
        if (bytes.length + 2 <= SPECS[s].data) {
          spec = SPECS[s];
          break;
        }
      }
      if (bytes.length + 2 > spec.data) {
        bytes = bytes.slice(0, spec.data - 2);
      }

      /* Encode Byte Mode bitstream */
      var bits = [];
      function pushBits(val, len) {
        for (var i = len - 1; i >= 0; i--) bits.push((val >> i) & 1);
      }
      pushBits(4, 4); /* Byte mode */
      pushBits(bytes.length, 8);
      for (var bi = 0; bi < bytes.length; bi++) pushBits(bytes[bi], 8);
      var maxBits = spec.data * 8;
      var term = Math.min(4, maxBits - bits.length);
      pushBits(0, term);
      while (bits.length % 8 !== 0) bits.push(0);

      var codewords = [];
      for (var ci = 0; ci < bits.length; ci += 8) {
        var b = 0;
        for (var k = 0; k < 8; k++) b = (b << 1) | bits[ci + k];
        codewords.push(b);
      }
      var pad = [0xec, 0x11];
      var pi = 0;
      while (codewords.length < spec.data) {
        codewords.push(pad[pi & 1]);
        pi++;
      }

      var ec = rsRemainder(codewords, spec.ec);
      var all = codewords.concat(ec);

      var n = spec.size;
      var mat = [];
      var used = [];
      for (var r = 0; r < n; r++) {
        mat[r] = new Array(n);
        used[r] = new Array(n);
        for (var c = 0; c < n; c++) {
          mat[r][c] = 0;
          used[r][c] = false;
        }
      }

      function setMod(row, col, val) {
        if (row < 0 || col < 0 || row >= n || col >= n) return;
        mat[row][col] = val ? 1 : 0;
        used[row][col] = true;
      }

      function drawFinder(top, left) {
        for (var dr = -1; dr <= 7; dr++) {
          for (var dc = -1; dc <= 7; dc++) {
            var rr = top + dr;
            var cc = left + dc;
            if (rr < 0 || cc < 0 || rr >= n || cc >= n) continue;
            var on =
              (dr >= 0 && dr <= 6 && (dc === 0 || dc === 6)) ||
              (dc >= 0 && dc <= 6 && (dr === 0 || dr === 6)) ||
              (dr >= 2 && dr <= 4 && dc >= 2 && dc <= 4);
            setMod(rr, cc, on ? 1 : 0);
          }
        }
      }

      drawFinder(0, 0);
      drawFinder(0, n - 7);
      drawFinder(n - 7, 0);

      for (var ai = 0; ai < spec.align.length; ai++) {
        var ac = spec.align[ai];
        for (var dr = -2; dr <= 2; dr++) {
          for (var dc = -2; dc <= 2; dc++) {
            var dark = Math.max(Math.abs(dr), Math.abs(dc)) !== 1;
            setMod(ac + dr, ac + dc, dark ? 1 : 0);
          }
        }
      }

      for (var t = 8; t < n - 8; t++) {
        setMod(6, t, (t % 2 === 0) ? 1 : 0);
        setMod(t, 6, (t % 2 === 0) ? 1 : 0);
      }
      setMod(n - 8, 8, 1); /* Dark module */

      /* Reserve format areas */
      for (var f = 0; f < 9; f++) {
        if (f !== 6) {
          used[8][f] = true;
          used[f][8] = true;
        }
      }
      for (var f2 = 0; f2 < 8; f2++) {
        used[8][n - 1 - f2] = true;
        used[n - 1 - f2][8] = true;
      }

      /* Place data bits in upward/downward zig-zag + Mask 0 ((r + c) % 2 === 0) */
      var bitIdx = 0;
      var totalBits = all.length * 8;
      var upward = true;
      for (var col = n - 1; col > 0; col -= 2) {
        if (col === 6) col--;
        for (var step = 0; step < n; step++) {
          var row = upward ? (n - 1 - step) : step;
          for (var sub = 0; sub < 2; sub++) {
            var cc = col - sub;
            if (used[row][cc]) continue;
            var bit = 0;
            if (bitIdx < totalBits) {
              bit = (all[bitIdx >> 3] >> (7 - (bitIdx & 7))) & 1;
              bitIdx++;
            }
            if ((row + cc) % 2 === 0) bit ^= 1;
            mat[row][cc] = bit;
            used[row][cc] = true;
          }
        }
        upward = !upward;
      }

      /* Write 15-bit format info for ECL=L (01), Mask=0 (000) -> 0x77C4 */
      var fmt = 0x77c4;
      for (var i = 0; i < 15; i++) {
        var fbit = (fmt >> i) & 1;
        /* Vertical copy */
        if (i < 6) mat[i][8] = fbit;
        else if (i < 8) mat[i + 1][8] = fbit;
        else mat[n - 15 + i][8] = fbit;
        /* Horizontal copy */
        if (i < 8) mat[8][n - 1 - i] = fbit;
        else if (i < 9) mat[8][15 - i] = fbit;
        else mat[8][14 - i] = fbit;
      }

      return mat;
    }

    function renderToCanvas(canvas, text) {
      var mat = buildMatrix(text);
      var n = mat.length;
      var quiet = 4;
      var ctx = canvas.getContext("2d");
      var size = canvas.width;
      var cell = Math.floor(size / (n + quiet * 2));
      var offset = Math.floor((size - cell * (n + quiet * 2)) / 2);

      ctx.fillStyle = "#ffffff";
      ctx.fillRect(0, 0, size, size);
      ctx.fillStyle = "#0b1224";
      for (var r = 0; r < n; r++) {
        for (var c = 0; c < n; c++) {
          if (mat[r][c]) {
            ctx.fillRect(offset + (c + quiet) * cell, offset + (r + quiet) * cell, cell, cell);
          }
        }
      }
    }

    return { renderToCanvas: renderToCanvas };
  })();

  /* =========================================================================
   * Application State
   * ========================================================================= */
  var state = {
    view: "games",
    currentAppId: null,
    info: null,
    config: null,
    games: [],
    currentGameDetail: null,
    revealedHidden: {},
    thumbExtracting: {}
  };

  function $(id) {
    return document.getElementById(id);
  }

  function showToast(msg) {
    var el = $("toast");
    el.textContent = msg;
    el.classList.remove("hidden");
    if (showToast._timer) clearTimeout(showToast._timer);
    showToast._timer = setTimeout(function () {
      el.classList.add("hidden");
    }, 3200);
  }

  function escapeHtml(str) {
    if (!str) return "";
    return String(str)
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function formatDateTime(unixSec) {
    if (!unixSec || unixSec <= 0) return "";
    var d = new Date(unixSec * 1000);
    var pad = function (n) { return n < 10 ? "0" + n : "" + n; };
    return (
      d.getFullYear() + "/" + pad(d.getMonth() + 1) + "/" + pad(d.getDate()) +
      " — " + pad(d.getHours()) + ":" + pad(d.getMinutes())
    );
  }

  function formatBytes(bytes) {
    if (!bytes || bytes <= 0) return "0 MB";
    var gb = bytes / (1024 * 1024 * 1024);
    if (gb >= 1) return gb.toFixed(1) + " GB";
    return (bytes / (1024 * 1024)).toFixed(0) + " MB";
  }

  function apiJson(url, opts) {
    return fetch(url, opts || {}).then(function (res) {
      return res.json().then(function (data) {
        if (!res.ok) {
          throw new Error((data && data.error) ? data.error : ("HTTP " + res.status));
        }
        return data;
      });
    });
  }

  /* =========================================================================
   * View Switching
   * ========================================================================= */
  function setView(name) {
    state.view = name;
    $("view-games").classList.toggle("hidden", name !== "games");
    $("view-game-detail").classList.toggle("hidden", name !== "detail");
    $("view-settings").classList.toggle("hidden", name !== "settings");
    window.scrollTo(0, 0);
  }

  /* =========================================================================
   * Data Loaders & Renderers
   * ========================================================================= */
  function loadProfileAndGames() {
    return Promise.all([
      apiJson("/api/profile"),
      apiJson("/api/games"),
      apiJson("/api/info")
    ]).then(function (results) {
      renderProfile(results[0]);
      state.games = results[1].games || [];
      state.info = results[2];
      renderGamesList();
      if (state.view === "settings") {
        renderAvcapStatus(state.info);
      }
    }).catch(function (err) {
      showToast("تعذّر تحديث البيانات: " + err.message);
    });
  }

  function renderProfile(p) {
    $("profile-level").textContent = p.level;
    $("profile-level-pct").textContent = p.progress_pct + "%";
    $("profile-level-bar").style.width = p.progress_pct + "%";
    $("total-platinum").textContent = p.platinum;
    $("total-gold").textContent = p.gold;
    $("total-silver").textContent = p.silver;
    $("total-bronze").textContent = p.bronze;
  }

  function renderGamesList() {
    var grid = $("games-grid");
    var empty = $("games-empty");
    grid.innerHTML = "";

    if (!state.games.length) {
      empty.classList.remove("hidden");
      $("games-subtitle").textContent = "لا توجد ألعاب مسجّلة";
      return;
    }

    empty.classList.add("hidden");
    $("games-subtitle").textContent = state.games.length + " لعبة — مرتّبة بآخر تروفي مفتوح";

    for (var i = 0; i < state.games.length; i++) {
      var g = state.games[i];
      var btn = document.createElement("button");
      btn.type = "button";
      btn.className = "game-card glass-card focusable";
      btn.setAttribute("data-appid", g.app_id);

      var coverHtml = g.cover_url
        ? '<img src="' + escapeHtml(g.cover_url) + '" alt="' + escapeHtml(g.title) + '" loading="lazy">'
        : '<span class="cover-placeholder">' + escapeHtml((g.title || "?").charAt(0).toUpperCase()) + "</span>";

      var archivedHtml = (g.status === "archived")
        ? '<span class="archived-tag">مؤرشفة</span>'
        : (!g.schema_ready && g.total_count === 0
            ? '<span class="schema-badge missing">تحتاج جلب التروفيز</span>'
            : "");

      var fillClass = (g.progress_pct === 100) ? "progress-fill complete" : "progress-fill";

      btn.innerHTML =
        '<div class="game-cover-wrap">' + coverHtml + "</div>" +
        '<div class="game-info">' +
          '<div class="game-title-row">' +
            '<div class="game-title">' + escapeHtml(g.title) + "</div>" +
            archivedHtml +
          "</div>" +
          '<div class="game-progress-row">' +
            '<div class="progress-track"><div class="' + fillClass + '" style="width:' + g.progress_pct + '%"></div></div>' +
            '<span class="progress-label">' + g.progress_pct + "%</span>" +
          "</div>" +
          '<div class="game-grades-row">' +
            '<div class="mini-grades">' +
              '<span class="mini-grade"><span class="trophy-ico">' + trophySvg("platinum") + "</span>" + (g.platinum_unlocked ? 1 : 0) + "</span>" +
              '<span class="mini-grade"><span class="trophy-ico">' + trophySvg("gold") + "</span>" + g.gold + "</span>" +
              '<span class="mini-grade"><span class="trophy-ico">' + trophySvg("silver") + "</span>" + g.silver + "</span>" +
              '<span class="mini-grade"><span class="trophy-ico">' + trophySvg("bronze") + "</span>" + g.bronze + "</span>" +
            "</div>" +
            "<span>" + g.unlocked_count + " / " + g.total_count + "</span>" +
          "</div>" +
        "</div>";

      (function (appId) {
        btn.addEventListener("click", function () {
          openGameDetail(appId);
        });
      })(g.app_id);

      grid.appendChild(btn);
    }
  }

  function openGameDetail(appId) {
    state.currentAppId = appId;
    apiJson("/api/games/" + encodeURIComponent(appId)).then(function (data) {
      state.currentGameDetail = data;
      renderGameDetail(data);
      setView("detail");
    }).catch(function (err) {
      showToast("تعذّر تحميل تروفيز اللعبة: " + err.message);
    });
  }

  function renderGameDetail(data) {
    var g = data.game;
    var trophies = data.trophies || [];

    var coverHtml = g.cover_url
      ? '<img src="' + escapeHtml(g.cover_url) + '" alt="' + escapeHtml(g.title) + '">'
      : '<span class="cover-placeholder">' + escapeHtml((g.title || "?").charAt(0).toUpperCase()) + "</span>";

    var archivedHtml = (g.status === "archived")
      ? ' <span class="archived-tag">مؤرشفة</span>'
      : "";

    var statusBadgeHtml = g.schema_ready
      ? '<span class="schema-badge ready">جاهزة للرصد</span>'
      : '<span class="schema-badge missing">تحتاج جلب قائمة التروفيز</span>';

    var actionBtnClass = g.schema_ready ? "secondary-btn focusable" : "primary-btn focusable";
    var actionBtnText = g.schema_ready ? "تحديث / استيراد التروفيز" : "تفعيل وجلب التروفيز";

    $("game-hero").innerHTML =
      '<div class="hero-cover">' + coverHtml + "</div>" +
      '<div class="hero-meta">' +
        '<h1 class="hero-title">' + escapeHtml(g.title) + archivedHtml + "</h1>" +
        '<div class="game-progress-row">' +
          '<div class="progress-track"><div class="progress-fill ' + (g.progress_pct === 100 ? "complete" : "") + '" style="width:' + g.progress_pct + '%"></div></div>' +
          '<span class="progress-label">' + g.progress_pct + "%</span>" +
        "</div>" +
        '<div class="game-grades-row">' +
          '<div class="mini-grades">' +
            '<span class="mini-grade"><span class="trophy-ico">' + trophySvg("platinum") + "</span>" + (g.platinum_unlocked ? 1 : 0) + "</span>" +
            '<span class="mini-grade"><span class="trophy-ico">' + trophySvg("gold") + "</span>" + g.gold + "</span>" +
            '<span class="mini-grade"><span class="trophy-ico">' + trophySvg("silver") + "</span>" + g.silver + "</span>" +
            '<span class="mini-grade"><span class="trophy-ico">' + trophySvg("bronze") + "</span>" + g.bronze + "</span>" +
          "</div>" +
          "<span>تم فتح " + g.unlocked_count + " من " + g.total_count + "</span>" +
        "</div>" +
        '<div class="hero-status-row">' +
          statusBadgeHtml +
          '<button type="button" id="btn-open-schema-modal" class="' + actionBtnClass + '">' + actionBtnText + "</button>" +
        "</div>" +
      "</div>";

    $("btn-open-schema-modal").addEventListener("click", function () {
      openSchemaModal(g);
    });

    /* Platinum Banner if earned */
    var platWrap = $("platinum-banner-wrap");
    if (g.platinum_unlocked) {
      platWrap.classList.remove("hidden");
      var platHasMedia = !!(g.platinum_clip_url || g.platinum_thumb_url);
      platWrap.innerHTML =
        '<button type="button" id="btn-open-platinum" class="platinum-card glass-card focusable">' +
          '<div class="modal-title-group">' +
            '<span class="trophy-ico large">' + trophySvg("platinum") + "</span>" +
            '<div>' +
              '<div class="trophy-name">تروفي بلاتيني — ' + escapeHtml(g.title) + "</div>" +
              '<div class="trophy-desc">إكمال 100% من جميع تروفيز اللعبة</div>' +
            "</div>" +
          "</div>" +
          '<div class="trophy-side">' +
            '<span class="unlock-date">' + escapeHtml(formatDateTime(g.platinum_at)) + "</span>" +
            (platHasMedia ? '<span class="media-badge">فيديو / لقطة</span>' : "") +
          "</div>" +
        "</button>";

      $("btn-open-platinum").addEventListener("click", function () {
        openTrophyModal(g.app_id, {
          api_name: "__platinum__",
          name: "تروفي بلاتيني — " + g.title,
          description: "حصلت على جميع تروفيز اللعبة بنسبة 100%.",
          grade: "platinum",
          unlocked_at: g.platinum_at,
          clip_url: g.platinum_clip_url,
          thumb_url: g.platinum_thumb_url
        });
      });
    } else {
      platWrap.classList.add("hidden");
      platWrap.innerHTML = "";
    }

    var unlocked = [];
    var locked = [];
    for (var i = 0; i < trophies.length; i++) {
      if (trophies[i].unlocked) unlocked.push(trophies[i]);
      else locked.push(trophies[i]);
    }

    $("unlocked-count-badge").textContent = unlocked.length;
    $("locked-count-badge").textContent = locked.length;

    var unlockedList = $("unlocked-list");
    var lockedList = $("locked-list");
    unlockedList.innerHTML = "";
    lockedList.innerHTML = "";

    if (trophies.length === 0) {
      $("unlocked-section").classList.add("hidden");
      $("locked-section").classList.remove("hidden");
      lockedList.innerHTML =
        '<div class="glass-card schema-empty-card">' +
          '<span class="schema-badge missing">تحتاج جلب قائمة التروفيز</span>' +
          "<p>لم يتم العثور على <code>steam_settings/achievements.json</code> لهذه اللعبة بعد. اضغط على الزر أدناه لجلب التروفيز من Steam أو استيرادها من جوالك وتفعيل رصدها في Playden.</p>" +
          '<button type="button" id="btn-empty-schema" class="primary-btn focusable">تفعيل وجلب التروفيز</button>' +
        "</div>";
      $("btn-empty-schema").addEventListener("click", function () {
        openSchemaModal(g);
      });
      return;
    }

    $("unlocked-section").classList.remove("hidden");
    $("locked-section").classList.remove("hidden");

    for (var u = 0; u < unlocked.length; u++) {
      unlockedList.appendChild(createUnlockedRow(g.app_id, unlocked[u]));
    }
    if (unlocked.length === 0) {
      unlockedList.innerHTML = '<div class="card-desc">لم يتم فتح أي تروفي في هذه اللعبة بعد.</div>';
    }

    for (var l = 0; l < locked.length; l++) {
      lockedList.appendChild(createLockedRow(g.app_id, locked[l]));
    }
    if (locked.length === 0) {
      lockedList.innerHTML = '<div class="card-desc">تم فتح جميع التروفيز!</div>';
    }
  }

  function createUnlockedRow(appId, t) {
    var row = document.createElement("button");
    row.type = "button";
    row.className = "trophy-row unlocked focusable";

    var iconHtml = t.icon_unlocked_url
      ? '<img src="' + escapeHtml(t.icon_unlocked_url) + '" alt="" loading="lazy">'
      : '<span class="trophy-ico">' + trophySvg(t.grade) + "</span>";

    var mediaHtml = "";
    if (t.thumb_url) {
      mediaHtml = '<img class="thumb-mini" src="' + escapeHtml(t.thumb_url) + '" alt="لقطة التروفي" loading="lazy">';
    } else if (t.clip_url) {
      mediaHtml = '<span class="media-badge">&#9654; لحظة الفتح</span>';
    }

    var rarityHtml = (t.rarity_pct >= 0) ? (" • " + t.rarity_pct.toFixed(1) + "%") : "";

    row.innerHTML =
      '<div class="trophy-icon-box">' + iconHtml + "</div>" +
      '<div class="trophy-body">' +
        '<div class="trophy-head-line">' +
          '<span class="trophy-ico">' + trophySvg(t.grade) + "</span>" +
          '<span class="trophy-name">' + escapeHtml(t.name) + "</span>" +
        "</div>" +
        '<div class="trophy-desc">' + escapeHtml(t.description || "") + escapeHtml(rarityHtml) + "</div>" +
      "</div>" +
      '<div class="trophy-side">' +
        '<span class="unlock-date">' + escapeHtml(formatDateTime(t.unlocked_at)) + "</span>" +
        mediaHtml +
      "</div>";

    row.addEventListener("click", function () {
      openTrophyModal(appId, t);
    });

    return row;
  }

  function createLockedRow(appId, t) {
    var row = document.createElement("div");
    row.className = "trophy-row locked";

    var key = appId + "::" + t.api_name;
    var isHidden = t.hidden && !state.revealedHidden[key];

    var iconUrl = t.icon_locked_url || t.icon_unlocked_url;
    var iconHtml = (iconUrl && !isHidden)
      ? '<img src="' + escapeHtml(iconUrl) + '" alt="" loading="lazy">'
      : '<span class="trophy-ico">' + trophySvg(t.grade) + "</span>";

    var bodyHtml =
      '<div class="trophy-head-line">' +
        '<span class="trophy-ico">' + trophySvg(t.grade) + "</span>" +
        '<span class="trophy-name">' + (isHidden ? "تروفي مخفي" : escapeHtml(t.name)) + "</span>" +
      "</div>" +
      '<div class="trophy-desc ' + (isHidden ? "blurred-text" : "") + '">' +
        (isHidden ? "تفاصيل هذا التروفي مخفية لتجنّب الحرق" : escapeHtml(t.description || "")) +
      "</div>";

    if (isHidden) {
      bodyHtml += '<button type="button" class="ghost-btn reveal-btn focusable">إظهار التروفي المخفي</button>';
    }

    row.innerHTML =
      '<div class="trophy-icon-box">' + iconHtml + "</div>" +
      '<div class="trophy-body">' + bodyHtml + "</div>";

    if (isHidden) {
      var rbtn = row.querySelector(".reveal-btn");
      rbtn.addEventListener("click", function () {
        state.revealedHidden[key] = true;
        if (state.currentGameDetail) {
          renderGameDetail(state.currentGameDetail);
        }
      });
    }

    return row;
  }

  /* =========================================================================
   * Trophy Media Lightbox + Automatic Canvas JPEG Thumbnail Extractor
   * ========================================================================= */
  function extractAndUploadThumb(videoEl, appId, apiName) {
    var key = appId + "::" + apiName;
    if (state.thumbExtracting[key]) return;
    state.thumbExtracting[key] = true;

    function captureFrame() {
      try {
        var vw = videoEl.videoWidth || 640;
        var vh = videoEl.videoHeight || 360;
        var maxW = 640;
        var scale = (vw > maxW) ? (maxW / vw) : 1;
        var cw = Math.max(160, Math.round(vw * scale));
        var ch = Math.max(90, Math.round(vh * scale));

        var canvas = document.createElement("canvas");
        canvas.width = cw;
        canvas.height = ch;
        var ctx = canvas.getContext("2d");
        ctx.drawImage(videoEl, 0, 0, cw, ch);

        var dataUrl = canvas.toDataURL("image/jpeg", 0.82);
        var b64 = dataUrl.split(",")[1];
        if (!b64) return;
        var bin = atob(b64);
        var bytes = new Uint8Array(bin.length);
        for (var i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);

        var uploadUrl = "/api/capture-thumb?app_id=" + encodeURIComponent(appId) +
                        "&api_name=" + encodeURIComponent(apiName);
        fetch(uploadUrl, {
          method: "POST",
          headers: { "Content-Type": "image/jpeg" },
          body: bytes
        }).then(function (res) {
          if (res.ok && state.currentAppId === appId && state.view === "detail") {
            return apiJson("/api/games/" + encodeURIComponent(appId)).then(function (d) {
              state.currentGameDetail = d;
              renderGameDetail(d);
            });
          }
        }).catch(function () { /* ignore non-fatal thumbnail save failure */ });
      } catch (e) {
        /* ignore canvas decode errors */
      }
    }

    videoEl.addEventListener("loadeddata", function onLoaded() {
      videoEl.removeEventListener("loadeddata", onLoaded);
      var dur = videoEl.duration;
      if (isFinite(dur) && dur > 2.5) {
        /* Aim near the trophy unlock moment (~1.5s before end) */
        var target = Math.max(0.2, dur - 1.5);
        videoEl.addEventListener("seeked", function onSeeked() {
          videoEl.removeEventListener("seeked", onSeeked);
          captureFrame();
        });
        try { videoEl.currentTime = target; } catch (e) { captureFrame(); }
      } else {
        captureFrame();
      }
    });
  }

  function openTrophyModal(appId, t) {
    var gradeInfo = GRADE_COLORS[t.grade] || GRADE_COLORS.bronze;
    $("modal-trophy-grade-ico").innerHTML = trophySvg(t.grade);
    $("modal-trophy-name").textContent = t.name;
    $("modal-trophy-meta").textContent =
      "تروفي " + gradeInfo.label + " • " + formatDateTime(t.unlocked_at);
    $("modal-trophy-desc").textContent = t.description || "";

    var area = $("modal-media-area");
    var actions = $("modal-media-actions");
    area.innerHTML = "";
    actions.innerHTML = "";

    if (t.clip_url) {
      var video = document.createElement("video");
      video.setAttribute("controls", "");
      video.setAttribute("muted", "");
      video.setAttribute("playsinline", "");
      video.setAttribute("preload", "metadata");
      video.muted = true;
      if (t.thumb_url) video.poster = t.thumb_url;
      video.src = t.clip_url;
      area.appendChild(video);

      if (!t.thumb_url) {
        extractAndUploadThumb(video, appId, t.api_name);
      }

      var dlClip = document.createElement("a");
      dlClip.className = "primary-btn focusable";
      dlClip.href = t.clip_url;
      dlClip.setAttribute("download", t.api_name + ".mp4");
      dlClip.textContent = "حفظ المقطع (MP4)";
      actions.appendChild(dlClip);
    } else if (t.thumb_url) {
      var img = document.createElement("img");
      img.src = t.thumb_url;
      img.alt = t.name;
      area.appendChild(img);
    } else {
      area.innerHTML = '<div class="no-media-box">لا توجد لقطة أو مقطع فيديو محفوظ لهذا التروفي.</div>';
    }

    if (t.thumb_url) {
      var dlImg = document.createElement("a");
      dlImg.className = "secondary-btn focusable";
      dlImg.href = t.thumb_url;
      dlImg.setAttribute("download", t.api_name + ".jpg");
      dlImg.textContent = "حفظ اللقطة (JPG)";
      actions.appendChild(dlImg);
    }

    $("modal-trophy").classList.remove("hidden");
    $("btn-close-trophy-modal").focus();
  }

  function closeTrophyModal() {
    var area = $("modal-media-area");
    var v = area.querySelector("video");
    if (v) {
      try { v.pause(); } catch (e) {}
      v.removeAttribute("src");
    }
    $("modal-trophy").classList.add("hidden");
  }

  /* =========================================================================
   * Settings View
   * ========================================================================= */
  function openSettings() {
    setView("settings");
    Promise.all([
      apiJson("/api/config"),
      apiJson("/api/info")
    ]).then(function (res) {
      state.config = res[0];
      state.info = res[1];
      renderSettings(state.config, state.info);
    }).catch(function (err) {
      showToast("تعذّر تحميل الإعدادات: " + err.message);
    });
  }

  function renderAvcapStatus(info) {
    if (!info) return;
    var cap = info.capture || {};
    var dot = $("avcap-dot");
    dot.className = "status-dot";
    var code = cap.code || "DISABLED";

    var labels = {
      ACTIVE: "نشط — جاري المراقبة والتصوير",
      DISABLED: "متوقف من الإعدادات",
      PAUSED_NO_GAMES: "متوقف مؤقتاً (لا توجد ألعاب Playden مثبتة)",
      PAUSED_120HZ: "متوقف مؤقتاً بسبب وضع 120Hz",
      BUSY_PROFILE_180: "متوقف مؤقتاً (بروفايل 180 محجوز من أداة أخرى)",
      REOPENING: "جاري إعادة فتح جلسة التصوير تلقائياً...",
      STARTING: "جاري تهيئة libSceAvcap2...",
      ERROR: "متوقف بسبب خطأ في Avcap2"
    };

    if (code === "ACTIVE") dot.classList.add("active");
    else if (code === "ERROR") dot.classList.add("error");
    else dot.classList.add("warn");

    $("avcap-code").textContent = (labels[code] || code) + " [" + code + "]";
    $("avcap-reason").textContent = cap.reason || "";

    var st = info.storage || {};
    $("storage-info").textContent =
      "المساحة الحرة المتبقية على /data/: " + formatBytes(st.free_bytes) +
      " من " + formatBytes(st.total_bytes);
  }

  function renderScanPaths(paths) {
    var box = $("scan-paths-list");
    box.innerHTML = "";
    for (var i = 0; i < paths.length; i++) {
      var p = paths[i];
      var row = document.createElement("div");
      row.className = "path-chip";
      row.innerHTML = '<span dir="ltr">' + escapeHtml(p) + "</span>";
      if (paths.length > 1) {
        var del = document.createElement("button");
        del.type = "button";
        del.className = "ghost-btn focusable";
        del.style.padding = "3px 10px";
        del.textContent = "حذف";
        (function (idx) {
          del.addEventListener("click", function () {
            var next = state.config.scan_paths.slice();
            next.splice(idx, 1);
            saveConfig({ scan_paths: next });
          });
        })(i);
        row.appendChild(del);
      }
      box.appendChild(row);
    }
  }

  function renderSettings(cfg, info) {
    $("sel-capture-mode").value = cfg.capture_mode || "off";
    var keyMsg = $("steam-key-msg");
    if (keyMsg) {
      keyMsg.classList.remove("err");
      if (cfg.has_steam_api_key) {
        keyMsg.textContent = "المفتاح محفوظ: " + (cfg.steam_api_key_masked || "****");
      } else {
        keyMsg.textContent = "غير مُدخل (اختياري — الاستيراد اليدوي يعمل بدون مفتاح).";
      }
    }
    renderAvcapStatus(info);
    renderScanPaths(cfg.scan_paths || []);
  }

  /* =========================================================================
   * Schema Activation Modal (Method A: Steam Web API | Method B: JSON/ZIP)
   * ========================================================================= */
  var schemaModalAppId = null;

  function openSchemaModal(game) {
    schemaModalAppId = game.app_id;
    $("modal-schema-title").textContent = "تفعيل وجلب تروفيز — " + (game.title || game.app_id);
    $("modal-schema-sub").textContent = "AppID: " + game.app_id +
      (game.steam_settings_dir ? (" | " + game.steam_settings_dir) : "");

    $("fetch-schema-msg").textContent = "";
    $("fetch-schema-msg").classList.remove("err");
    $("import-schema-msg").textContent = "";
    $("import-schema-msg").classList.remove("err");
    $("inp-modal-steam-key").value = "";
    $("file-schema-import").value = "";

    apiJson("/api/config").then(function (cfg) {
      state.config = cfg;
      if (cfg.has_steam_api_key) {
        $("modal-steam-key-status").textContent =
          "مفتاح Steam Web API محفوظ (" + (cfg.steam_api_key_masked || "****") + "). اضغط الزر أدناه لجلب التروفيز والأيقونات.";
        $("modal-steam-key-row").classList.add("hidden");
      } else {
        $("modal-steam-key-status").textContent =
          "أدخل مفتاح Steam Web API أدناه (سيُحفظ تلقائياً في الإعدادات) ثم اضغط «جلب التروفيز من Steam»:";
        $("modal-steam-key-row").classList.remove("hidden");
      }
    }).catch(function () {});

    $("modal-schema").classList.remove("hidden");
    $("btn-fetch-steam-schema").focus();
  }

  function closeSchemaModal() {
    $("modal-schema").classList.add("hidden");
  }

  function handleFetchSteamSchema() {
    if (!schemaModalAppId) return;
    var msg = $("fetch-schema-msg");
    var btn = $("btn-fetch-steam-schema");
    msg.classList.remove("err");

    var enteredKey = ($("inp-modal-steam-key").value || "").trim();
    var payload = {};
    if (enteredKey) {
      payload.api_key = enteredKey;
      payload.save_key = true;
    }

    btn.disabled = true;
    msg.textContent = "جاري الاتصال بـ Steam وجلب القائمة ونسب الندرة والأيقونات (قد يستغرق بضع ثوانٍ)...";

    apiJson("/api/games/" + encodeURIComponent(schemaModalAppId) + "/fetch-schema", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(payload)
    }).then(function (r) {
      btn.disabled = false;
      msg.textContent = "تم جلب وتفعيل " + r.trophies_count + " تروفي بنجاح (تم حفظ " + r.icons_saved + " أيقونة)!";
      showToast("تم تفعيل " + r.trophies_count + " تروفي بنجاح");
      loadProfileAndGames();
      openGameDetail(schemaModalAppId);
      setTimeout(closeSchemaModal, 900);
    }).catch(function (err) {
      btn.disabled = false;
      msg.classList.add("err");
      msg.textContent = "خطأ: " + err.message;
    });
  }

  function handleImportSchema() {
    if (!schemaModalAppId) return;
    var input = $("file-schema-import");
    var msg = $("import-schema-msg");
    var btn = $("btn-import-schema");
    msg.classList.remove("err");

    if (!input.files || !input.files.length) {
      msg.classList.add("err");
      msg.textContent = "اختر ملف achievements.json أو أرشيف steam_settings.zip أولاً";
      return;
    }

    var file = input.files[0];
    btn.disabled = true;
    msg.textContent = "جاري رفع واستيراد ملف التروفيز والأيقونات...";

    fetch("/api/games/" + encodeURIComponent(schemaModalAppId) + "/import-schema", {
      method: "POST",
      headers: { "Content-Type": "application/octet-stream" },
      body: file
    }).then(function (res) {
      return res.json().then(function (d) {
        if (!res.ok) throw new Error((d && d.error) ? d.error : "فشل الاستيراد");
        return d;
      });
    }).then(function (r) {
      btn.disabled = false;
      msg.textContent = "تم استيراد وتفعيل " + r.trophies_count + " تروفي (أيقونات محفوظة: " + r.icons_saved + ")!";
      showToast("تم استيراد " + r.trophies_count + " تروفي بنجاح");
      loadProfileAndGames();
      openGameDetail(schemaModalAppId);
      setTimeout(closeSchemaModal, 900);
    }).catch(function (err) {
      btn.disabled = false;
      msg.classList.add("err");
      msg.textContent = "خطأ: " + err.message;
    });
  }

  function saveConfig(patch) {
    return apiJson("/api/config", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(patch)
    }).then(function (updated) {
      state.config = updated;
      showToast("تم حفظ الإعدادات");
      return apiJson("/api/info").then(function (info) {
        state.info = info;
        renderSettings(state.config, state.info);
      });
    }).catch(function (err) {
      showToast("خطأ في حفظ الإعدادات: " + err.message);
    });
  }

  function runHealthCheck() {
    var box = $("health-report");
    box.textContent = "جاري فحص مسارات Playden...";
    apiJson("/api/health").then(function (h) {
      var lines = [];
      lines.push("إجمالي الألعاب المكتشفة: " + h.total_games_found +
                 " (بملف تروفيز: " + h.games_with_schema +
                 " | بملف حفظ: " + h.games_with_saves + ")");
      var roots = h.roots || [];
      for (var i = 0; i < roots.length; i++) {
        lines.push((roots[i].exists ? "✓ " : "✗ ") + roots[i].path +
                   " (" + roots[i].games_found + " لعبة)");
      }
      var dg = h.detected_games || [];
      for (var j = 0; j < dg.length; j++) {
        lines.push("• " + dg[j].title + " [" + dg[j].app_id + "] — " +
                   "schema: " + (dg[j].has_schema ? "موجود" : "ناقص") +
                   " | save: " + (dg[j].has_save ? "موجود" : "لم يُنشأ بعد"));
      }
      box.innerHTML = "<pre class=\"log-viewer\" dir=\"auto\">" + escapeHtml(lines.join("\n")) + "</pre>";
    }).catch(function (err) {
      box.textContent = "فشل الفحص: " + err.message;
    });
  }

  function loadAppLog() {
    var viewer = $("log-viewer");
    viewer.textContent = "جاري تحميل app.log...";
    fetch("/api/logs").then(function (r) { return r.text(); }).then(function (txt) {
      viewer.textContent = txt || "(السجل فارغ حالياً)";
      viewer.scrollTop = viewer.scrollHeight;
    }).catch(function (err) {
      viewer.textContent = "فشل تحميل السجل: " + err.message;
    });
  }

  function handleRestoreUpload() {
    var input = $("file-restore");
    var msg = $("restore-msg");
    msg.classList.remove("err");
    if (!input.files || !input.files.length) {
      msg.classList.add("err");
      msg.textContent = "اختر ملف نسخة احتياطية .zip أولاً";
      return;
    }
    var file = input.files[0];
    msg.textContent = "جاري رفع واستعادة النسخة الاحتياطية...";

    fetch("/api/restore", {
      method: "POST",
      headers: { "Content-Type": "application/zip" },
      body: file
    }).then(function (res) {
      return res.json().then(function (d) {
        if (!res.ok) throw new Error((d && d.error) ? d.error : "فشلت الاستعادة");
        return d;
      });
    }).then(function () {
      msg.textContent = "تمت استعادة النسخة الاحتياطية بنجاح!";
      showToast("تمت استعادة الأرشيف بنجاح");
      loadProfileAndGames();
    }).catch(function (err) {
      msg.classList.add("err");
      msg.textContent = "خطأ: " + err.message;
    });
  }

  /* =========================================================================
   * QR Code Modal
   * ========================================================================= */
  function openQrModal() {
    var url = (state.info && state.info.url) ? state.info.url : window.location.href;
    $("qr-url-text").textContent = url;
    QR.renderToCanvas($("qr-canvas"), url);
    $("modal-qr").classList.remove("hidden");
    $("btn-close-qr-modal").focus();
  }

  /* =========================================================================
   * WebSocket Live Updates
   * ========================================================================= */
  function connectWebSocket() {
    try {
      var proto = (window.location.protocol === "https:") ? "wss://" : "ws://";
      var ws = new WebSocket(proto + window.location.host + "/ws");
      ws.onmessage = function (evt) {
        try {
          var msg = JSON.parse(evt.data);
          if (msg.type === "trophy_unlocked") {
            showToast("تم فتح تروفي: " + (msg.trophy_name || ""));
            loadProfileAndGames();
            if (state.view === "detail" && state.currentAppId === msg.app_id) {
              openGameDetail(msg.app_id);
            }
          } else if (msg.type === "clip_saved" || msg.type === "refresh") {
            loadProfileAndGames();
            if (state.view === "detail" && state.currentAppId) {
              openGameDetail(state.currentAppId);
            }
          }
        } catch (e) {}
      };
      ws.onclose = function () {
        setTimeout(connectWebSocket, 4000);
      };
    } catch (e) {}
  }

  /* =========================================================================
   * DualSense / Keyboard Navigation Helpers (Circle / Escape closes modal or back)
   * ========================================================================= */
  function setupKeyboardNavigation() {
    document.addEventListener("keydown", function (e) {
      if (e.key === "Escape" || e.key === "Backspace") {
        if (document.activeElement &&
            (document.activeElement.tagName === "INPUT" || document.activeElement.tagName === "SELECT")) {
          return;
        }
        if (!$("modal-schema").classList.contains("hidden")) {
          e.preventDefault();
          closeSchemaModal();
        } else if (!$("modal-trophy").classList.contains("hidden")) {
          e.preventDefault();
          closeTrophyModal();
        } else if (!$("modal-qr").classList.contains("hidden")) {
          e.preventDefault();
          $("modal-qr").classList.add("hidden");
        } else if (state.view !== "games") {
          e.preventDefault();
          setView("games");
        }
      }
    });
  }

  /* =========================================================================
   * Event Wiring & Boot
   * ========================================================================= */
  function init() {
    hydrateStaticIcons();
    setupKeyboardNavigation();

    $("btn-home").addEventListener("click", function () {
      setView("games");
      loadProfileAndGames();
    });
    $("btn-back-games").addEventListener("click", function () {
      setView("games");
    });
    $("btn-back-from-settings").addEventListener("click", function () {
      setView("games");
    });
    $("btn-settings").addEventListener("click", openSettings);
    $("btn-qr").addEventListener("click", openQrModal);
    $("btn-close-qr-modal").addEventListener("click", function () {
      $("modal-qr").classList.add("hidden");
    });
    $("btn-close-trophy-modal").addEventListener("click", closeTrophyModal);
    $("btn-close-schema-modal").addEventListener("click", closeSchemaModal);

    $("modal-trophy").addEventListener("click", function (e) {
      if (e.target === $("modal-trophy")) closeTrophyModal();
    });
    $("modal-qr").addEventListener("click", function (e) {
      if (e.target === $("modal-qr")) $("modal-qr").classList.add("hidden");
    });
    $("modal-schema").addEventListener("click", function (e) {
      if (e.target === $("modal-schema")) closeSchemaModal();
    });

    $("btn-fetch-steam-schema").addEventListener("click", handleFetchSteamSchema);
    $("btn-import-schema").addEventListener("click", handleImportSchema);

    $("sel-capture-mode").addEventListener("change", function () {
      saveConfig({ capture_mode: this.value });
    });

    $("btn-save-steam-key").addEventListener("click", function () {
      var inp = $("inp-steam-key");
      var val = (inp.value || "").trim();
      inp.value = "";
      saveConfig({ steam_api_key: val });
    });

    $("btn-install-sound").addEventListener("click", function () {
      var msg = $("sound-msg");
      msg.classList.remove("err");
      msg.textContent = "جاري نسخ صوت التروفي لألعاب Playden...";
      apiJson("/api/install-sound", { method: "POST" }).then(function (r) {
        msg.textContent = "تم التثبيت في " + r.updated_games + " لعبة (نسخ احتياطية محفوظة: " + r.backups_created + ")";
        showToast("تم تفعيل صوت التروفي بنجاح");
      }).catch(function (err) {
        msg.classList.add("err");
        msg.textContent = "خطأ: " + err.message;
      });
    });

    $("btn-restore").addEventListener("click", handleRestoreUpload);
    $("btn-health-check").addEventListener("click", runHealthCheck);
    $("btn-refresh-log").addEventListener("click", loadAppLog);

    function triggerRescan() {
      apiJson("/api/rescan", { method: "POST" }).then(function () {
        showToast("تم تحديث قائمة الألعاب والتروفيز");
        loadProfileAndGames();
      }).catch(function (err) {
        showToast("خطأ في الفحص: " + err.message);
      });
    }
    $("btn-rescan-top").addEventListener("click", triggerRescan);
    $("btn-rescan-settings").addEventListener("click", triggerRescan);

    $("btn-add-path").addEventListener("click", function () {
      var inp = $("inp-custom-path");
      var val = (inp.value || "").trim();
      if (!val || val.charAt(0) !== "/") {
        showToast("أدخل مساراً كاملاً يبدأ بـ /");
        return;
      }
      var list = (state.config && state.config.scan_paths) ? state.config.scan_paths.slice() : [];
      if (list.indexOf(val) === -1) list.push(val);
      inp.value = "";
      saveConfig({ scan_paths: list });
    });

    loadProfileAndGames();
    connectWebSocket();
  }

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", init);
  } else {
    init();
  }
})();

/* CloudFetch web UI. ES5 only (var, function, XMLHttpRequest) so the PS5's old WebKit runs it. */
(function () {
  'use strict';

  var $ = function (id) { return document.getElementById(id); };
  var destinations = [];
  var lastJobsJson = '';
  var pollTimer = null;

  function esc(s) {
    return String(s === undefined || s === null ? '' : s)
      .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;').replace(/"/g, '&quot;');
  }

  function size(b) {
    if (b === undefined || b === null || b < 0) return '?';
    var u = ['B', 'KB', 'MB', 'GB', 'TB'];
    var i = 0;
    while (b >= 1024 && i < u.length - 1) { b = b / 1024; i++; }
    return (i ? b.toFixed(2) : String(Math.round(b))) + ' ' + u[i];
  }

  function duration(s) {
    if (s === undefined || s === null || s < 0) return '';
    s = Math.round(s);
    var h = Math.floor(s / 3600), m = Math.floor((s % 3600) / 60), sec = s % 60;
    if (h) return h + 'h ' + m + 'm';
    if (m) return m + 'm ' + sec + 's';
    return sec + 's';
  }

  function api(method, path, body, cb) {
    var x = new XMLHttpRequest();
    x.open(method, path, true);
    x.setRequestHeader('Content-Type', 'application/json');
    x.onreadystatechange = function () {
      if (x.readyState !== 4) return;
      var data = null;
      try { data = JSON.parse(x.responseText); } catch (e) { data = x.responseText; }
      if (x.status === 401 && path !== '/api/login') { showLogin(); }
      if (cb) cb(x.status, data);
    };
    x.send(body ? JSON.stringify(body) : null);
  }

  function msg(el, text, ok) {
    el.className = 'msg ' + (ok ? 'ok' : 'err');
    el.textContent = text;
  }

  /* ---------------------------------------------------------- login */
  function showLogin() {
    $('login').className = 'overlay';
    $('pin').focus();
  }
  function hideLogin() { $('login').className = 'overlay hidden'; }
  $('pinBtn').onclick = function () {
    api('POST', '/api/login', { pin: $('pin').value }, function (st, d) {
      if (st === 200) { hideLogin(); $('pinErr').textContent = ''; refreshAll(); }
      else $('pinErr').textContent = (d && d.error) || 'Wrong PIN';
    });
  };
  $('pin').onkeydown = function (e) { if ((e.keyCode || e.which) === 13) $('pinBtn').onclick(); };

  /* ---------------------------------------------------------- tabs */
  function tab(name) {
    var pages = ['Queue', 'Settings', 'Log'];
    for (var i = 0; i < pages.length; i++) {
      $('page' + pages[i]).className = pages[i] === name ? '' : 'hidden';
      $('tab' + pages[i]).className = 'btn tab' + (pages[i] === name ? ' active' : '');
    }
    if (name === 'Settings') { loadSettings(); loadUpdate(); }
    if (name === 'Log') loadLog();
  }
  $('tabQueue').onclick = function () { tab('Queue'); };
  $('tabSettings').onclick = function () { tab('Settings'); };
  $('tabLog').onclick = function () { tab('Log'); };

  /* ---------------------------------------------------------- status */
  function loadStatus() {
    api('GET', '/api/status', null, function (st, d) {
      if (st !== 200 || !d) return;
      $('ver').textContent = 'v' + d.version;
      var chips = [];
      chips.push('<span class="chip">' + esc(d.platform) + (d.firmware !== 'n/a' ? ' ' + esc(d.firmware) : '') + '</span>');
      chips.push('<span class="chip">' + esc(d.ip) + ':' + d.port + '</span>');
      var k = d.kstuff || {};
      var kc = k.state === 'active' ? 'ok' : (k.state === 'inactive' ? 'warn' : '');
      chips.push('<span class="chip ' + kc + '" title="' + esc(k.detail) + '">kstuff: ' + esc(k.state) + '</span>');
      var s = d.smp || {};
      chips.push('<span class="chip ' + (s.reachable ? 'ok' : '') + '">ShadowMount+: ' +
        (s.reachable ? esc(s.version || 'on') : 'not found') + '</span>');
      $('chips').innerHTML = chips.join('');
    });
  }

  /* ---------------------------------------------------------- destinations */
  function loadDestinations() {
    api('GET', '/api/destinations', null, function (st, d) {
      if (st !== 200 || !d) return;
      destinations = d;
      var sel = $('dest');
      var keep = sel.value;
      var html = '<option value="auto">Auto (images to external drive, others to default folder)</option>';
      for (var i = 0; i < d.length; i++) {
        var free = d[i].free >= 0 ? ' - ' + size(d[i].free) + ' free' : '';
        html += '<option value="' + esc(d[i].path) + '">' + esc(d[i].label) + free + '</option>';
      }
      html += '<option value="__custom">Custom path...</option>';
      sel.innerHTML = html;
      if (keep) sel.value = keep;
      if (!sel.value) sel.value = 'auto';
      destHint();
    });
  }
  function destHint() {
    var v = $('dest').value;
    $('customDest').className = v === '__custom' ? '' : 'hidden';
    var hint = '';
    for (var i = 0; i < destinations.length; i++) {
      if (destinations[i].path === v) {
        var d = destinations[i];
        if (d.kind === 'internal') hint = 'Internal storage. Fine for game folders and .pkg files; ShadowMountPlus advises keeping disk images on an external drive.';
        else if (d.smp) hint = 'ShadowMountPlus scans this folder.';
        if (!d.exists) hint += ' The folder will be created.';
      }
    }
    if (v === 'auto') hint = 'Disk images (.ffpkg, .exfat, .ffpfs) go to the first connected external drive.';
    $('destHint').textContent = hint;
  }
  $('dest').onchange = destHint;

  function chosenDest() {
    var v = $('dest').value;
    if (v === '__custom') return $('customDest').value.replace(/^\s+|\s+$/g, '');
    return v;
  }

  /* ---------------------------------------------------------- add */
  function addOptions() {
    return {
      dest: chosenDest(),
      extract: $('optExtract').checked,
      delete_archive: $('optDelete').checked,
      install: $('optInstall').checked,
      stream_install: $('optStream').checked,
      as_one_archive: $('optOne').checked,
      smp_rescan: $('optRescan').checked,
      password: $('password').value,
      auth: $('auth').value,
      elf_action: $('elfAction').value
    };
  }

  $('addBtn').onclick = function () {
    var o = addOptions();
    o.links = $('links').value;
    if (!o.links.replace(/\s/g, '')) { msg($('addMsg'), 'Paste at least one link.', false); return; }
    if (!o.dest) { msg($('addMsg'), 'Enter a custom path.', false); return; }
    $('addBtn').disabled = true;
    api('POST', '/api/jobs', o, function (st, d) {
      $('addBtn').disabled = false;
      if (st === 200) {
        msg($('addMsg'), 'Added ' + d.ids.length + ' job(s).', true);
        $('links').value = '';
        pollJobs();
      } else msg($('addMsg'), (d && d.error) || ('Error ' + st), false);
    });
  };

  $('listBtn').onclick = function () {
    var o = addOptions();
    o.url = $('listUrl').value.replace(/^\s+|\s+$/g, '');
    if (!o.url) { msg($('addMsg'), 'Enter the list address.', false); return; }
    $('listBtn').disabled = true;
    msg($('addMsg'), 'Loading list...', true);
    api('POST', '/api/list', o, function (st, d) {
      $('listBtn').disabled = false;
      if (st === 200) { msg($('addMsg'), 'Added ' + d.ids.length + ' job(s) from the list.', true); pollJobs(); }
      else msg($('addMsg'), (d && d.error) || ('Error ' + st), false);
    });
  };

  $('optStream').onchange = function () {
    if ($('optStream').checked) $('optInstall').checked = true;
  };

  /* ---------------------------------------------------------- queue */
  function jobButtons(j) {
    var b = [];
    var s = j.state;
    if (s === 'queued' || s === 'downloading' || s === 'resolving') b.push(['pause', 'Pause']);
    if (s === 'paused') b.push(['resume', 'Resume']);
    if (s === 'failed' || s === 'cancelled') b.push(['retry', 'Retry']);
    if (s !== 'done' && s !== 'cancelled' && s !== 'failed') b.push(['cancel', 'Cancel']);
    b.push(['remove', 'Remove']);
    var h = '';
    for (var i = 0; i < b.length; i++)
      h += '<button class="btn" data-id="' + j.id + '" data-act="' + b[i][0] + '">' + b[i][1] + '</button>';
    return h;
  }

  function renderJobs(list) {
    if (!list.length) { $('jobs').innerHTML = '<p class="hint">Nothing queued yet.</p>'; return; }
    var active = document.activeElement;
    var focusKey = active && active.getAttribute ? (active.getAttribute('data-id') + ':' + active.getAttribute('data-act')) : '';
    var h = '';
    for (var i = list.length - 1; i >= 0; i--) {
      var j = list[i];
      var pct = 0;
      var extracting = j.state === 'extracting';
      if (extracting) pct = j.extract_pct;
      else if (j.bytes_total > 0) pct = j.bytes_done * 100 / j.bytes_total;
      else if (j.state === 'done') pct = 100;
      var meta = [];
      if (j.state === 'downloading') {
        meta.push(size(j.bytes_done) + ' of ' + size(j.bytes_total));
        if (j.speed > 0) meta.push(size(j.speed) + '/s');
        if (j.eta > 0) meta.push(duration(j.eta) + ' left');
        if (j.nfiles > 1) meta.push('file ' + (j.cur + 1) + ' of ' + j.nfiles);
      } else if (extracting) {
        meta.push('extracting ' + pct.toFixed(1) + '%');
      } else if (j.bytes_total > 0) {
        meta.push(size(j.bytes_total));
        if (j.nfiles > 1) meta.push(j.nfiles + ' files');
      }
      if (j.retries > 0 && j.state === 'downloading') meta.push('retry ' + j.retries);
      h += '<div class="job">' +
        '<div class="job-title">' + esc(j.name || ('Job ' + j.id)) +
        '<span class="badge ' + esc(j.state) + '">' + esc(j.state) + '</span></div>' +
        '<div class="bar' + (extracting ? ' extract' : '') + '"><div style="width:' + Math.min(100, pct).toFixed(1) + '%"></div></div>' +
        '<div class="job-meta">' + esc(meta.join(' - ')) + '</div>' +
        '<div class="job-dest">' + esc(j.result_path || j.dest) + '</div>' +
        (j.note ? '<div class="job-note">' + esc(j.note) + '</div>' : '') +
        (j.error ? '<div class="job-err">' + esc(j.error) + '</div>' : '') +
        '<div>' + jobButtons(j) + '</div></div>';
    }
    $('jobs').innerHTML = h;
    if (focusKey) {
      var btns = $('jobs').getElementsByTagName('button');
      for (var k = 0; k < btns.length; k++)
        if (btns[k].getAttribute('data-id') + ':' + btns[k].getAttribute('data-act') === focusKey) { btns[k].focus(); break; }
    }
  }

  $('jobs').onclick = function (e) {
    var t = e.target || e.srcElement;
    if (!t || !t.getAttribute) return;
    var id = t.getAttribute('data-id'), act = t.getAttribute('data-act');
    if (!id || !act) return;
    if (act === 'remove' && !window.confirm('Remove this job? Partial downloads are deleted; finished files stay.')) return;
    api('POST', '/api/jobs/' + id + '/' + act, {}, function (st, d) {
      if (st !== 200) alertMsg((d && d.error) || 'Error');
      pollJobs();
    });
  };

  function alertMsg(t) { msg($('addMsg'), t, false); }

  $('clearBtn').onclick = function () { api('POST', '/api/jobs/clear', {}, function () { pollJobs(); }); };

  function pollJobs() {
    api('GET', '/api/jobs', null, function (st, d) {
      if (st !== 200 || !d || typeof d === 'string') return;
      var s = JSON.stringify(d);
      if (s !== lastJobsJson) { lastJobsJson = s; renderJobs(d); }
    });
  }

  /* ---------------------------------------------------------- settings */
  function loadSettings() {
    api('GET', '/api/settings', null, function (st, d) {
      if (st !== 200 || !d) return;
      $('sPort').value = d.port;
      $('sPin').value = '';
      $('sPin').placeholder = d.pin_set ? 'set (leave empty to keep)' : 'no PIN';
      $('sParallel').value = String(d.max_parallel);
      $('sConns').value = String(d.connections);
      $('sRetries').value = d.max_retries;
      $('sSpeed').value = d.speed_limit_kbps;
      $('sDest').value = d.default_dest;
      $('sImgDest').value = d.default_image_dest;
      $('sRatio').value = d.extract_ratio_pct;
      $('sSmpPort').value = d.smp_port;
      $('sNotifyDone').checked = d.notify_done;
      $('sNotifyErr').checked = d.notify_errors;
      $('sRescan').checked = d.smp_rescan;
      $('sChmod').checked = d.chmod_internal;
      $('sBrowser').checked = d.open_browser;
      $('sKeep').checked = d.keep_partial_on_cancel;
      $('sAutoUpd').checked = d.auto_update;
      $('sPin').setAttribute('data-was-set', d.pin_set ? '1' : '0');
    });
  }

  $('saveSettings').onclick = function () {
    var o = {
      port: parseInt($('sPort').value, 10),
      max_parallel: parseInt($('sParallel').value, 10),
      connections: parseInt($('sConns').value, 10),
      max_retries: parseInt($('sRetries').value, 10),
      speed_limit_kbps: parseInt($('sSpeed').value, 10) || 0,
      default_dest: $('sDest').value,
      default_image_dest: $('sImgDest').value,
      extract_ratio_pct: parseInt($('sRatio').value, 10),
      smp_port: parseInt($('sSmpPort').value, 10),
      notify_done: $('sNotifyDone').checked,
      notify_errors: $('sNotifyErr').checked,
      smp_rescan: $('sRescan').checked,
      chmod_internal: $('sChmod').checked,
      open_browser: $('sBrowser').checked,
      keep_partial_on_cancel: $('sKeep').checked,
      auto_update: $('sAutoUpd').checked
    };
    var pin = $('sPin').value;
    if (pin) o.pin = pin === '-' ? '' : pin;
    api('POST', '/api/settings', o, function (st, d) {
      if (st === 200) msg($('setMsg'), 'Saved.' + (d.restart_needed ? ' Restart the payload to use the new port.' : '') +
        ' To remove the PIN, type - in the PIN field.', true);
      else msg($('setMsg'), (d && d.error) || 'Error', false);
    });
  };

  /* ---------------------------------------------------------- updates */
  var updTimer = null;
  function loadUpdate() {
    api('GET', '/api/update', null, function (st, d) {
      if (st !== 200 || !d) return;
      var t = 'This is CloudFetch ' + d.current + '. ';
      if (d.state === 'checking') t += 'Checking for updates...';
      else if (d.state === 'updating' || d.state === 'restarting') t += (d.step || 'Updating') + '...';
      else if (d.available) t += 'Version ' + d.latest + ' is available.';
      else if (d.latest) t += 'It is up to date.';
      else t += 'Not checked yet.';
      $('updInfo').textContent = t;
      $('updApply').className = d.available && d.state !== 'updating' && d.state !== 'restarting' ? 'btn primary big' : 'btn primary big hidden';
      if (d.error) msg($('updMsg'), d.error, false);
      var busy = d.state === 'checking' || d.state === 'updating' || d.state === 'restarting';
      if (busy && !updTimer) updTimer = setInterval(loadUpdate, 1500);
      if (!busy && updTimer) { clearInterval(updTimer); updTimer = null; }
    });
  }
  $('updCheck').onclick = function () {
    $('updMsg').className = 'msg';
    api('POST', '/api/update/check', {}, function () { setTimeout(loadUpdate, 300); });
  };
  $('updApply').onclick = function () {
    if (!window.confirm('Update now? Running downloads pause for a moment and then continue.')) return;
    api('POST', '/api/update/apply', {}, function () {
      msg($('updMsg'), 'Updating. This page reconnects when the new version is running.', true);
      setTimeout(loadUpdate, 300);
    });
  };
  api('GET', '/api/status', null, function (st, d) {
    if (st === 200 && d && d.ip) $('sendUrl').textContent = 'http://' + d.ip + ':' + d.port + '/send';
  });

  $('rescanBtn').onclick = function () {
    api('POST', '/api/smp/rescan', {}, function (st, d) {
      if (st === 200) msg($('setMsg'), 'Rescan queued' + (d.deferred ? ' (waiting: ' + d.deferred + ')' : '') + '.', true);
      else msg($('setMsg'), (d && d.error) || 'Error', false);
    });
  };

  $('shutdownBtn').onclick = function () {
    if (!window.confirm('Stop CloudFetch? Downloads continue when you load it again.')) return;
    api('POST', '/api/shutdown', {}, function () {
      document.body.innerHTML = '<main><div class="card"><h2>CloudFetch stopped</h2><p>Send the payload again to restart it.</p></div></main>';
      if (pollTimer) clearInterval(pollTimer);
    });
  };

  /* ---------------------------------------------------------- log */
  function loadLog() {
    var x = new XMLHttpRequest();
    x.open('GET', '/api/log', true);
    x.onreadystatechange = function () {
      if (x.readyState === 4 && x.status === 200) {
        $('log').textContent = x.responseText;
        $('log').scrollTop = $('log').scrollHeight;
      }
    };
    x.send(null);
  }
  $('logRefresh').onclick = loadLog;

  /* ---------------------------------------------------------- start */
  function refreshAll() {
    loadStatus();
    loadDestinations();
    pollJobs();
  }

  api('GET', '/api/ping', null, function (st, d) {
    if (d && d.pin_required && !d.authed) showLogin();
    else refreshAll();
  });
  var ticks = 0;
  pollTimer = setInterval(function () {
    if ($('login').className.indexOf('hidden') < 0) return;
    pollJobs();
    ticks++;
    if (ticks % 10 === 0) loadStatus();
    if (ticks % 30 === 0) loadDestinations();
  }, 1000);
})();

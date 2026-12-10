// IDBFS names its IndexedDB database after the mount point, not the URL path.
// The upstream app mounts /twill. Never mount, read or migrate that store.
Module['twillMoveStorageReady'] = false;
Module.preRun = Module.preRun || [];
Module.preRun.push(function () {
  var root = '/twill-move';
  var dependency = 'twill-move-saved-files';
  addRunDependency(dependency);
  FS.mkdir(root);
  FS.mount(IDBFS, {}, root);
  FS.syncfs(true, function (err) {
    // Do not start with an empty in-memory tree after a failed restore: a
    // later flush could overwrite an existing project in this fork's store.
    if (err) {
      abort('Twill Move could not open its saved projects: ' + err);
      return;
    }
    Module['twillMoveStorageReady'] = true;
    removeRunDependency(dependency);
  });
});

// The native write hook calls this on the UI thread. Coalesce overlapping
// flushes: edits made while the first flush is pending still reach IndexedDB.
Module['twillMovePersist'] = (function () {
  var busy = false, again = false;
  function run() {
    busy = true;
    FS.syncfs(false, function (err) {
      if (err) {
        console.error('Twill Move could not save its files:', err);
        if (Module['setStatus']) Module['setStatus']('Save failed. Keep this tab open and check browser storage.');
      }
      busy = false;
      if (again) { again = false; run(); }
    });
  }
  return function () { if (busy) again = true; else run(); };
})();

// tests/mac64/rt: the Electron test app's main process: its native module, the runtime it runs on, then quit
const { app } = require('electron');
const addon = require('./addon.node');
app.whenReady().then(() => {
  console.log(addon.hello());
  console.log(`electron ${process.versions.electron} arch ${process.arch}`);
  app.quit();
});

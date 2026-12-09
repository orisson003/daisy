// tests/mac64/rt: the same module through Electron's Node (ELECTRON_RUN_AS_NODE: no window server needed)
const addon = require(require('path').join(__dirname, 'addon.node'));
console.log(addon.hello());
console.log(`node ${process.versions.node} arch ${process.arch}`);

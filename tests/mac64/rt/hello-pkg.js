// tests/mac64/rt: a script packed into a Node binary with pkg (RT_PKG=1 in rt_test.sh)
const os = require('os');
let s = 0; for (let i = 0; i < 100000; i++) s += i % 7;
console.log(`packed node ${process.version} sum ${s} json ${JSON.stringify({a: [1, 2, {b: 'c'}]})}`);

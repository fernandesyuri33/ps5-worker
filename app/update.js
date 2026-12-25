// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Yuri Fernandes
// Runs on the console, sent by update.sh: puts a new program in the app.
// Arguments: the app's folder, the packed program, its checksum.
const fs = require('fs'), zlib = require('zlib'), crypto = require('crypto');
const [, , folder, packed, sum] = process.argv;
const program = zlib.gunzipSync(fs.readFileSync(packed));
if (crypto.createHash('sha256').update(program).digest('hex') !== sum) throw new Error('bad copy');
fs.writeFileSync(folder + '/eboot.new', program);
fs.chmodSync(folder + '/eboot.new', 0o777);
fs.renameSync(folder + '/eboot.new', folder + '/eboot.bin');
fs.unlinkSync(packed);
console.log('updated', program.length, 'bytes');

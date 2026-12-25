// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Yuri Fernandes
// Runs on the console, sent by install.sh: checks every file of the unpacked
// app against its checksum and moves it into place.
// Arguments: title id, "new" or "replace", scratch folder, homebrew folder.
const fs = require('fs'), crypto = require('crypto');
const [, , id, mode, scratch, homebrew] = process.argv;
if (id !== 'PPSA99078') throw new Error('not our title id');
const unpacked = `${scratch}/app-${id}`, target = `${homebrew}/${id}`;
const sums = fs.readFileSync(`${unpacked}.sha256`, 'utf8').trim().split('\n');
for (const line of sums) {
  const data = fs.readFileSync(`${unpacked}/${id}/${line.slice(66)}`);
  if (crypto.createHash('sha256').update(data).digest('hex') !== line.slice(0, 64)) {
    throw new Error('bad copy of ' + line.slice(66));
  }
}
// Every file of the app gets the widest permissions, like other homebrew.
const open = (path) => {
  fs.chmodSync(path, 0o777);
  if (!fs.statSync(path).isDirectory()) return;
  for (const name of fs.readdirSync(path)) open(`${path}/${name}`);
};
open(`${unpacked}/${id}`);
if (fs.existsSync(target)) {
  if (mode !== 'replace') throw new Error('already installed; use "replace"');
  fs.rmSync(target, { recursive: true });
}
fs.renameSync(`${unpacked}/${id}`, target);
fs.rmdirSync(unpacked);
for (const end of ['.tar.gz', '.sha256']) fs.unlinkSync(unpacked + end);
console.log('installed', sums.length, 'files in', target);

'use strict'
const assert = require('node:assert/strict')
const { Database } = require('./index.js')

const db = new Database(process.argv[2])
try {
  db.query('CREATE TABLE IF NOT EXISTS visits (id serial, name text, note text)')
  const { columns, rows } = db.query(
    'INSERT INTO visits(name,note) VALUES ($1,$2) RETURNING id,name,note',
    ["O'Reilly 🐘", null],
  )
  assert.deepEqual(columns, ['id', 'name', 'note'])
  assert.equal(rows[0][2], null)
  console.log(rows[0].map(v => v ?? 'NULL').join('\t'))
  assert.throws(() => db.query('SELECT 1/0'), { code: '22012' })
  assert.throws(() => db.query('SELECT $1::text', ['a\0b']), TypeError)
  assert.deepEqual(db.query('SELECT $1::text', ['']).rows, [['']])
} finally {
  db.close()
}
assert.throws(() => db.query('SELECT 1'), /closed/)

import { PGlite } from '@electric-sql/pglite';
import { readFileSync } from 'node:fs';
import { deepStrictEqual, equal } from 'node:assert/strict';

const db = new PGlite();
const schema = 'sql/001_create_tenant_members.sql';
const stages = [
  [schema, '定义四个非空字段', checkColumns,
    '列的写法是「列名 类型 约束」。例如商品表中的 price BIGINT NOT NULL。',
    '两种编号用 BIGINT，角色用 VARCHAR(20)，加入时间用 TIMESTAMPTZ。'],
  [schema, '约束成员关系唯一，并添加表和列的数据库注释', checkUnique,
    '把两个编号放进一个表级约束。建表后用 COMMENT ON 说明表和四列。',
    '参考 UNIQUE (course_id, student_id)，注释语法见 docs/level-01.md。'],
  ['sql/002_add_member.sql', '重复添加成员时保留首次记录', checkInsert,
    '用参数绑定四个值，尝试插入后由数据库处理唯一冲突。',
    '在 VALUES 后使用 ON CONFLICT (列名, 列名) DO NOTHING。'],
  ['sql/003_read_folder.sql', '只返回调用者在所选租户中可读的目录', checkRead,
    '用 JOIN 连接两张表的租户编号。检查同租户有两名成员时会返回几行。',
    'WHERE 同时限制成员的用户编号、路径中的租户编号和目录编号。'],
  ['sql/004_create_child.sql', '只在有权访问的父目录下写入', checkCreate,
    '让 SELECT 仅在调用者有权访问父目录时产生一行，作为 INSERT 的输入。',
    'SELECT 的四列依次取新编号、父目录所属租户、新名称、父目录编号。'],
];

async function checkColumns(sql) {
  await db.exec(sql);
  const { rows } = await db.query(`
    SELECT column_name, data_type, is_nullable, character_maximum_length
    FROM information_schema.columns
    WHERE table_schema = 'public' AND table_name = 'tenant_members'`);
  for (const [name, type] of Object.entries({
    tenant_id: 'bigint', user_id: 'bigint', role: 'character varying',
    joined_at: 'timestamp with time zone',
  })) {
    const column = rows.find(row => row.column_name === name);
    if (!column) throw Error('缺少列 ' + name);
    equal(column.data_type, type, name + ' 的类型不符合题意');
    equal(column.is_nullable, 'NO', name + ' 需要非空约束');
    if (name === 'role') equal(column.character_maximum_length, 20, '角色名长度应为 20');
  }
  const foreignKeys = await db.query(`
    SELECT 1 FROM pg_constraint WHERE conrelid = 'tenant_members'::regclass AND contype = 'f'`);
  equal(foreignKeys.rows.length, 0, '本关采用无物理外键设计');
}

async function checkUnique() {
  const keys = await db.query(`
    SELECT constraint_name
    FROM information_schema.table_constraints
    JOIN information_schema.key_column_usage
      USING (constraint_catalog, constraint_schema, constraint_name, table_schema, table_name)
    WHERE table_schema = 'public' AND table_name = 'tenant_members'
      AND constraint_type IN ('PRIMARY KEY', 'UNIQUE')
    GROUP BY constraint_name
    HAVING array_agg(column_name::text ORDER BY column_name) = ARRAY['tenant_id', 'user_id']`);
  if (!keys.rows.length) throw Error('请给 tenant_id 和 user_id 添加联合唯一约束或联合主键');

  const { rows } = await db.query(`
    SELECT 'tenant_members' AS name, obj_description('tenant_members'::regclass, 'pg_class') AS description
    UNION ALL
    SELECT attname, col_description(attrelid, attnum)
    FROM pg_attribute
    WHERE attrelid = 'tenant_members'::regclass AND attnum > 0 AND NOT attisdropped`);
  const missing = rows.filter(row => !row.description?.trim()).map(row => row.name);
  if (missing.length) throw Error('缺少数据库注释：' + missing.join('、'));

  await db.exec(`INSERT INTO tenant_members (tenant_id, user_id, role, joined_at)
    VALUES (100, 42, 'member', now()), (200, 42, 'member', now()), (100, 43, 'member', now())`);
  try {
    await db.exec(`INSERT INTO tenant_members (tenant_id, user_id, role, joined_at)
      VALUES (100, 42, 'admin', now())`);
  } catch (error) {
    if (error.code === '23505') return;
    throw error;
  }
  throw Error('重复的 (100, 42) 被写入了两次');
}

async function checkInsert(sql) {
  await db.query(sql, [200, 51, 'member', '2026-01-02T00:00:00Z']);
  await db.query(sql, [200, 51, 'admin', '2026-01-03T00:00:00Z']);
  const { rows } = await db.query(`SELECT role, joined_at = '2026-01-02T00:00:00Z' AS original
    FROM tenant_members WHERE tenant_id = 200 AND user_id = 51`);
  deepStrictEqual(rows, [{ role: 'member', original: true }], '应保留首次写入的角色和时间');
}

async function checkRead(sql) {
  await db.exec(`CREATE TABLE folders (id integer PRIMARY KEY, tenant_id bigint NOT NULL,
    name text NOT NULL, parent_id integer);
    INSERT INTO folders (id, tenant_id, name, parent_id)
    VALUES (17, 100, '合同', NULL), (42, 200, '报表', NULL)`);
  for (const [args, expected] of [
    [[43, 100, 17], [{ id: 17, name: '合同' }]],
    [[51, 200, 42], [{ id: 42, name: '报表' }]],
    [[43, 200, 42], []], [[42, 100, 42], []], [[51, 100, 17], []], [[43, 100, 99], []],
  ]) {
    const { rows } = await db.query(sql, args);
    deepStrictEqual(rows, expected, '参数 ' + args.join(', ') + '，实际返回 ' + JSON.stringify(rows));
  }
}

async function checkCreate(sql) {
  const snapshot = async () => (await db.query('SELECT id, tenant_id::int, name, parent_id FROM folders ORDER BY id')).rows;
  const before = await snapshot();
  for (const args of [[42, 100, 42], [43, 200, 42], [43, 100, 99]]) {
    await db.query(sql, [...args, 77, '新目录']);
    deepStrictEqual(await snapshot(), before, '无权写入或父目录不存在时目录树发生了变化，参数 ' + args);
  }
  await db.query(sql, [43, 100, 17, 78, '附件']);
  deepStrictEqual(await snapshot(), [...before, { id: 78, tenant_id: 100, name: '附件', parent_id: 17 }],
    '合法请求应在目录 17 下新增一条记录');
}

const hint = process.argv[2];
try {
  for (const [index, [file, goal, check, first, second]] of stages.entries()) {
    const label = '1.' + (index + 1) + ' ' + goal;
    try {
      await check(readFileSync(file, 'utf8'));
      console.log('通过', label);
    } catch (error) {
      console.log('待完成', label, '\n编辑', file, '\n原因', error.message);
      if (error.position) console.log('SQL 字符位置', error.position);
      if (hint === 'hint' || hint === 'hint2') console.log('提示 1', first);
      if (hint === 'hint2') console.log('提示 2', second);
      console.log('查看提示 ./check hint 或 ./check hint2，修改后运行 ./check');
      process.exitCode = 1;
      break;
    }
  }
  if (!process.exitCode) console.log('第 1 关 SQL 练习通过。下一步接入 C++ API，验证 HTTP 请求。');
} finally {
  await db.close();
}

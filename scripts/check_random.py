#!/usr/bin/env python3
"""Compares random queries over random tables with DuckDB.

Each seed makes three tables with columns of random types, scales, orders and nulls, and then queries of all supported
forms. `umbrette check` runs each one with all strategies and plans and with one and several workers.

usage: check_random.py <first seed> <end> [queries per seed] [path to the umbrette binary]
"""
import os
import random
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORDS = ["alpha", "beta", "gamma", "delta", "eps", "zeta", "eta", "theta", "", "Alpha", "a b", "ab%c", "x_y", "quo'te", 'dou"ble', "co,mma", "ünï"]


# Errors that depend on the values of a table. All other queries have to work.
LIMITS = ("only known for ASCII so far", "too many digits to be rounded")


class Column:
    def __init__(self, name, kind, sql, nullable, unique=False, values=None, scale=0):
        self.name, self.kind, self.sql, self.nullable, self.unique, self.values, self.scale = name, kind, sql, nullable, unique, values, scale


class Table:
    def __init__(self, name, rows, columns, keys=()):
        self.name, self.rows, self.columns, self.keys = name, rows, columns, keys

    def ddl(self):
        parts = [f'{c.name} {c.sql}{"" if c.nullable else " not null"}{" unique" if c.unique else ""}' for c in self.columns]
        return f'create table {self.name} ({", ".join(parts + [f"unique ({a}, {b})" for a, b in self.keys])})'

    def csv(self):
        def field(v):
            if v is None:
                return ""
            s = str(v)
            return '"' + s.replace('"', '""') + '"' if s == "" or any(ch in s for ch in ',"\n') else s
        return "".join(",".join(field(c.values[i]) for c in self.columns) + "\n" for i in range(self.rows))


def decimal(r, magnitude, scale):
    v = r.randint(-magnitude, magnitude)
    if not scale:
        return str(v)
    digits = str(abs(v)).rjust(scale + 1, "0")
    return ("-" if v < 0 else "") + digits[:-scale] + "." + digits[-scale:]


def text(v):
    return "'" + v.replace("'", "''") + "'"


def make_column(r, name, rows):
    kind = r.choice(["small", "int", "dec", "dec", "few", "many", "date", "bool", "double"])
    nullable = r.random() < .5
    share = r.choice([.02, .3, .95]) if nullable else 0
    scale = 0
    if kind == "small":
        lo = r.choice([0, -5, 100])
        sql, make = "bigint", lambda: lo + r.randint(0, 9)
    elif kind == "int":
        m = r.choice([100, 10**5, 10**9])
        sql, make = "bigint", lambda: r.randint(-m, m)
    elif kind == "dec":
        scale = r.randint(0, 4)
        m = r.choice([50, 10**4, 10**8])
        sql, make = f"decimal({r.randint(10, 14)}, {scale})", lambda: decimal(r, m, scale)
    elif kind == "few":
        words = r.sample(WORDS, r.randint(1, 8))
        sql, make = "varchar", lambda: r.choice(words)
    elif kind == "many":
        most, ends = r.choice([(10**6, ["", "-", " z", "%"]), (40, [""])])  # those of two columns with few numbers are often the same
        sql, make = "varchar", lambda: r.choice(WORDS) + str(r.randint(0, most)) + r.choice(ends)
    elif kind == "date":
        first, days = r.choice([(1992, 60), (1970, 20000), (1999, 400)])
        import datetime
        start = datetime.date(first, 1, 1)
        sql, make = "date", lambda: (start + datetime.timedelta(days=r.randint(0, days))).isoformat()
    elif kind == "bool":
        sql, make = "boolean", lambda: r.choice(["true", "false"])
    else:
        sql, make = "double", lambda: r.choice([0.0, 0.5, -1.25, 1e6, r.randint(-1000, 1000) / 8])
    values = [None if r.random() < share else make() for _ in range(rows)]
    return Column(name, {"small": "int"}.get(kind, kind) if kind != "many" and kind != "few" else kind, sql, nullable, values=values, scale=scale)


def make_tables(r):
    small = r.choice([0, 1, 7, 60, 300])
    large = r.choice([0, 1, 50, 2000, 5000])
    def others(prefix, rows, n):
        return [make_column(r, f"{prefix}{i}", rows) for i in range(n)]
    d = [Column("d_id", "int", "bigint", False, unique=r.random() < .8, values=r.sample(range(1, small * 2 + 1), small))] + others("d_", small, r.randint(2, 6))
    def reference(rows):
        nulls = r.choice([0, .1])
        return Column("f_d", "int", "bigint", nulls > 0, values=[None if r.random() < nulls else r.randint(1, max(1, small * 2)) for _ in range(rows)])
    codes = [w + str(i) for i in range(small // 8 + 1) for w in WORDS]  # keys that are strings, of which f has some that d does not have
    d.append(Column("d_s", "many", "varchar", False, unique=True, values=r.sample(codes, small)))
    strings = Column("f_s", "many", "varchar", True, values=[None if r.random() < .1 else r.choice(codes) for _ in range(large)])
    pairs = [(a, b) for a in range(1, small + 1) for b in range(r.randint(0, 3))]
    f = [Column("f_id", "int", "bigint", False, unique=True, values=r.sample(range(large * 3 + 1), large)), reference(large), strings,
         Column("f_n", "int", "bigint", True, values=[r.choice([0, 1, 2, 3, None]) for _ in range(large)])] + others("f_", large, r.randint(3, 8))
    e = [Column("e_d", "int", "bigint", False, values=[a for a, _ in pairs]), Column("e_n", "int", "bigint", False, values=[b for _, b in pairs])] + others("e_", len(pairs), r.randint(1, 4))
    tables = [Table("d", small, d), Table("f", large, f), Table("e", len(pairs), e, [("e_d", "e_n")])]
    for t in tables:
        r.shuffle(t.columns)
    return tables


NUMBERS = ("int", "dec")


class Scope:
    """Columns with the names that a query can use for them."""
    def __init__(self, columns):
        self.columns = columns  # pairs of a name and a Column

    def of(self, *kinds):
        return [(n, c) for n, c in self.columns if c.kind in kinds]


class Queries:
    def __init__(self, r, tables):
        self.r = r
        self.tables = {t.name: t for t in tables}

    # Values come with a kind, which is "double" if they are not exact.
    def number(self, s, depth=1):
        r = self.r
        columns = s.of(*NUMBERS)
        p = r.random()
        if depth <= 0 or p < .5:
            if columns and r.random() < .8:
                n, c = r.choice(columns)
                return n, c.kind
            return (str(r.randint(0, 20)), "int") if r.random() < .6 else (decimal(r, 500, r.randint(1, 2)), "dec")
        if p < .8:
            (a, _), (b, _) = self.number(s, depth - 1), self.number(s, depth - 1)
            return f"({a} {r.choice('+-')} {b})", "dec"
        if p < .9 and columns:
            n, _ = r.choice(columns)
            return f"({n} * {r.choice([str(r.randint(0, 9)), decimal(r, 99, 1), '0.50'])})", "dec"
        if p < .95:
            (a, _), (b, _) = self.number(s, depth - 1), self.number(s, depth - 1)
            return f"(case when {self.condition(s, 0)} then {a} else {b} end)", "dec"
        (a, _), (b, _) = self.number(s, 0), self.number(s, 0)
        return r.choice([f"coalesce({a}, {b})", f"abs({a})", f"(-{a})" if not a.startswith("-") else a]), "dec"

    def value(self, s, depth=1):
        r = self.r
        p = r.random()
        if p < .4:
            return self.number(s, depth)
        if p < .5:
            return self.made(s)
        if p < .58:
            (a, _), (b, _) = self.number(s, 0), self.number(s, 0)
            return f"({a} / nullif({b}, 0))", "double"
        if p < .65 and s.of("date"):
            n, _ = r.choice(s.of("date"))
            return f"extract(year from {n})", "int"
        if p < .7:
            return self.condition(s, 1), "bool"
        if p < .75 and s.of("few"):
            return f"(case when {self.condition(s, 0)} then {r.choice(s.of('few'))[0]} end)", "few"
        if p < .78 and s.of("few", "many"):
            n, _ = r.choice(s.of("few", "many"))
            return f"substring({n} from {r.randint(1, 3)} for {r.randint(0, 3)})", "few"
        if p < .8:
            return f"(case when {self.condition(s, 0)} then 'yes' when {self.condition(s, 0)} then 'no' else 'maybe' end)", "few"
        n, c = r.choice(s.columns)
        return n, c.kind

    def made(self, s):
        """What a function makes of one or two columns."""
        r = self.r
        strings, dates = [n for n, _ in s.of("few", "many")], [n for n, _ in s.of("date")]
        p = r.random()
        if p < .5 and strings:
            a, b = r.choice(strings), r.choice(strings)
            return r.choice([(f"length({a})", "int"), (f"{r.choice(['lower', 'upper'])}({a})", "many"), (f"coalesce({a}, {b})", "many"), (f"coalesce({a}, 'none')", "many"),
                             (f"(case when {self.condition(s, 0)} then {a} when {self.condition(s, 0)} then 'some' else {b} end)", "many"), (f"{r.choice(['greatest', 'least'])}({a}, {b})", "many")])
        if p < .75 and dates:
            a, b = r.choice(dates), r.choice(dates)
            return r.choice([(f"extract({r.choice(['month', 'day', 'quarter', 'dow', 'isodow', 'doy', 'week'])} from {a})", "int"), (f"({a} - {b})", "int"), (f"({a} {r.choice('+-')} {r.randint(0, 400)})", "date"),
                             (f"cast(date_trunc('{r.choice(['week', 'month', 'quarter', 'year'])}', {a}) as date)", "date"),
                             (f"cast({a} {r.choice('+-')} interval '{r.randint(0, 20)}' {r.choice(['day', 'month', 'year'])} as date)", "date")])
        (a, _), (b, _) = self.number(s, 0), self.number(s, 0)
        return r.choice([(f"{r.choice(['floor', 'ceil', 'round'])}({a})", "double"), (f"round({a}, {r.randint(0, 3)})", "double"), (f"{r.choice(['floor', 'ceil', 'round'])}({a} / nullif({b}, 0))", "double"),
                         (f"{r.choice(['greatest', 'least'])}({a}, {b})", "dec")])

    def literal(self, c):
        """One that often occurs in the column."""
        r = self.r
        known = [v for v in c.values[:200] if v is not None] if c.values else []
        v = r.choice(known) if known and r.random() < .8 else None
        if c.kind in NUMBERS:
            return str(v) if v is not None else decimal(r, 1000, r.randint(0, 3))
        if c.kind == "double":
            return repr(float(v)) if v is not None and "e" not in repr(float(v)) else "0.5"
        if c.kind == "date":
            return f"date '{v or '1995-06-15'}'"
        if c.kind == "bool":
            return r.choice(["true", "false"])
        return text(v if v is not None else r.choice(WORDS))

    def condition(self, s, depth=1):
        r = self.r
        if depth > 0 and r.random() < .5:
            a, b = self.condition(s, depth - 1), self.condition(s, depth - 1)
            return r.choice([f"({a} and {b})", f"({a} or {b})", f"(not {a})"])
        n, c = r.choice(s.columns)
        p = r.random()
        if p < .1:
            return f"{n} is {r.choice(['', 'not '])}null"
        if c.kind == "bool":
            return n
        if c.kind in ("few", "many") and p < .35:
            v = r.choice(WORDS)
            return f"{n} {r.choice(['', 'not '])}like {text(r.choice(['%', '', '_']) + v[:3] + r.choice(['%', '', '_%']))}"
        if p < .5:
            return f"{n} {r.choice(['', 'not '])}in ({', '.join(self.literal(c) for _ in range(r.randint(1, 5)))})"
        if p < .65:
            a, b = self.literal(c), self.literal(c)
            return f"{n} {r.choice(['', 'not '])}between {a} and {b}"
        op = r.choice(["<", "<=", ">", ">=", "=", "<>"])
        if c.kind in ("few", "many") and p < .8:
            return f"{n} {op} {r.choice(s.of('few', 'many'))[0]}"
        if c.kind in NUMBERS and p < .8:
            return f"{self.number(s, 1)[0]} {op} {self.number(s, 1)[0]}"
        return f"{n} {op} {self.literal(c)}"

    def aggregate(self, s):
        r = self.r
        p = r.random()
        if p < .2:
            return "count(*)", "int"
        if p < .35:
            return f"count({r.choice(s.columns)[0]})", "int"
        if p < .6:
            return f"sum({self.number(s)[0]})", "dec"
        if p < .7:
            return f"avg({self.number(s)[0]})", "double"
        if p < .75 and s.of("double"):
            return f"sum({r.choice(s.of('double'))[0]})", "double"
        if p < .95:
            n, c = r.choice([x for x in s.columns if x[1].kind not in ("double", "bool")] or s.columns[:1])
            if c.kind in ("double", "bool"):
                return "count(*)", "int"
            return f"{r.choice(['min', 'max'])}({n})", c.kind
        return f"(sum({self.number(s, 0)[0]}) - count(*))", "dec"

    def source(self):
        """FROM and WHERE, and what one can use there."""
        r = self.r
        t = self.tables
        columns = lambda name, alias="": [((alias + "." if alias else "") + c.name, c) for c in t[name].columns]
        p = r.random()
        if p < .3:
            name = r.choice("dfe")
            return name, Scope(columns(name)), []
        if p < .55:
            on = r.choice(["f_d = d_id", "f_s = d_s", "f_n = d_id", "d_id = f_d + 1"])
            return "f, d", Scope(columns("f") + columns("d")), [on]
        if p < .7:
            more = "" if r.random() < .5 else f" and {self.condition(Scope(columns('d')), 0)}"
            if r.random() < .3:
                more += f" and {self.condition(Scope(columns('f')), 0)}"
            return f"f left join d on {r.choice(['f_d = d_id', 'f_d = d_id', 'f_s = d_s'])}{more}", Scope(columns("f") + columns("d")), []
        if p < .8:
            return "f, e, d", Scope(columns("f") + columns("e") + columns("d")), ["f_d = e_d", "f_n = e_n", "e_d = d_id"]
        if p < .87 and t["d"].rows < 100:
            return "d a, d b", Scope(columns("d", "a") + columns("d", "b")), [f"a.d_id {r.choice(['=', '<'])} b.d_id"]
        if p < .93:
            return f"d left join f on {r.choice(['d_id = f_d', 'd_s = f_s'])}", Scope(columns("f") + columns("d")), []
        inner, tables = Scope(columns("f")), "f where "
        if r.random() < .5:  # groups of a join
            inner, tables = Scope(columns("f") + columns("e")), "f, e where f_d = e_d and f_n = e_n and "
        value, kind = self.aggregate(inner)
        made = [("k", next(c for c in t["f"].columns if c.name == "f_d")), ("v", Column("v", kind, "", True))]
        return f"d, (select f_d as k, {value} as v from {tables}{self.condition(inner)} group by f_d) g", Scope(columns("d") + made), ["k = d_id"]

    def wrapped(self, a):
        """An aggregate, or something made of it that has a value also without rows."""
        r = self.r
        if r.random() < .5:
            return a
        n = r.randint(-9, 9)
        return r.choice([f"coalesce({a}, {r.randint(-1, 3)})", f"case when {a} is null then {n} else {r.choice([n, r.randint(-9, 9)])} end",
                         f"case when {a} > 0 then 1 else {r.choice(['0', 'null'])} end"])

    def subquery(self, s):
        r = self.r
        t = self.tables
        names = {n for n, _ in s.columns}
        f = Scope([("x." + c.name, c) for c in t["f"].columns])
        e = Scope([("y." + c.name, c) for c in t["e"].columns])
        also = f" and {self.condition(f, 0)}" if r.random() < .6 else ""
        keys = [n for n in ("d_id", "f_d", "e_d") if n in names]
        if "d_s" in names and r.random() < .15:
            return r.choice([f"{r.choice(['', 'not '])}exists (select * from f x where x.f_s = d_s{also})", f"d_s in (select x.f_s from f x where {self.condition(f)})"])
        if "f_s" in names and r.random() < .15:
            d = Scope([("z." + c.name, c) for c in t["d"].columns])
            return r.choice([f"{r.choice(['', 'not '])}exists (select * from d z where z.d_s = f_s and {self.condition(d, 0)})", f"f_s {r.choice(['', 'not '])}in (select z.d_s from d z where {self.condition(d)})"])
        if not keys:
            return None
        k = r.choice(keys)
        p = r.random()
        if p < .25:
            return f"{r.choice(['', 'not '])}exists (select * from f x where x.f_d = {k}{also})"
        if p < .4:
            return f"{k} in (select x.f_d from f x where {self.condition(f)})"
        if p < .5:
            return f"{k} in (select x.f_d from f x group by x.f_d having count(*) > {r.randint(0, 5)})"
        if p < .6 and k != "f_d":
            return f"{k} not in (select y.e_d from e y where {self.condition(e)})"
        if p < .7 and "f_id" in names:
            return f"{r.choice(['', 'not '])}exists (select * from f x where x.f_d = {k} and x.f_id <> f_id{also})"
        if p < .85:
            a, kind = self.aggregate(f)
            joined = r.choice(["", "", ", e y", ", d y"])
            on = {"": "", ", e y": " and x.f_d = y.e_d and x.f_n = y.e_n", ", d y": " and x.f_n = y.d_id"}[joined]
            if kind in ("int", "dec", "double") and (a.startswith("count") or a.startswith("sum") or a.startswith("avg")):
                a = self.wrapped(a)
                return f"{self.number(s, 0)[0]} {r.choice(['<', '>='])} (select {a} from f x{joined} where x.f_d = {k}{on}{also})"
        if p < .95:
            a, kind = self.aggregate(f)
            if kind in ("int", "dec", "double") and not a.startswith("m"):
                a = self.wrapped(a)
                return f"{self.number(s, 0)[0]} {r.choice(['<', '>='])} (select {a} from f x where {self.condition(f)})"
        return f"({k} in (select x.f_d from f x where {self.condition(f)}) or {self.condition(s, 0)})" if k != "f_d" else None

    def query(self):
        """The text and the kinds of the columns, and whether the order is complete."""
        r = self.r
        source, s, conditions = self.source()
        conditions = list(conditions)
        if r.random() < .7:
            conditions.append(self.condition(s, 2))
        if r.random() < .3:
            sub = self.subquery(s)
            if sub:
                conditions.append(sub)
        if r.random() < .06 and any(n == "f_id" for n, _ in s.columns):  # several that can read their table at once
            x = Scope([("x." + c.name, c) for c in self.tables["f"].columns])
            for _ in range(r.randint(2, 3)):
                value = r.choice(["f_id", "f_id", "f_n", "f_d"])
                also = "".join(f" and {self.condition(x, r.randint(0, 1))}" for _ in range(r.randint(0, 2)))
                conditions.append(f"{r.choice(['', 'not '])}exists (select * from f x where x.f_d = f_d and x.{value} {r.choice(['<>', '<>', '<', '>='])} {value}{also})")
        where = f" where {' and '.join(conditions)}" if conditions else ""
        p = r.random()
        having = ""
        if p < .4:
            items = [self.value(s) for _ in range(r.randint(1, 5))]
            distinct = "distinct " if r.random() < .25 and not any(k == "double" for _, k in items) else ""
            group = ""
        else:
            distinct = ""
            keys = []
            for _ in range(r.choice([0, 1, 1, 2, 3])):
                v, k = self.value(s, 0) if r.random() < .3 else (lambda x: (x[0], x[1].kind))(r.choice(s.columns))
                if k != "double" and not v[0].isdigit() and v[0] != "-" and v[1:2] != "-":
                    keys.append((v, k))
            if r.random() < .1:  # keys that are the same in all rows; without rows there is still no group
                same_everywhere = [("(3 + 4)", "int"), ("(2.5 * 2)", "dec")]
                if any(n == "f_id" for n, _ in s.columns):
                    same_everywhere.append(("(f_id - f_id)", "int"))
                keys += r.sample(same_everywhere, r.randint(1, len(same_everywhere)))
            items = keys + [self.aggregate(s) for _ in range(r.randint(1, 4))]
            if r.random() < .15:
                n, c = r.choice(s.columns)
                if c.kind != "double":
                    items.append((f"count(distinct {n})", "int"))
            group = f" group by {', '.join(v for v, _ in keys)}" if keys else ""
            total = lambda kinds: next((f"(select {a} from {source}{where})", k) for a, k in iter(lambda: self.aggregate(s), None) if k in kinds)
            if keys and r.random() < .1:  # of the same rows
                items.append(total(NUMBERS + ("double",)))
            if r.random() < .25:
                a, k = self.aggregate(s)
                if k in NUMBERS:
                    having = f" having {a} {r.choice(['>', '<=', '<>'])} {r.randint(-5, 50) if r.random() < .6 else total(NUMBERS)[0]}"
        names = [f"c{i}" for i in range(len(items))]
        text_ = f"select {distinct}{', '.join(f'{v} as {n}' for (v, _), n in zip(items, names))} from {source}{where}{group}{having}"
        exact = [n for n, (_, k) in zip(names, items) if k != "double"]
        complete = len(exact) == len(items)
        if r.random() < .8 and exact:
            order = r.sample(exact, len(exact)) if complete else exact[:1]
            if not complete or r.random() < .3:
                order = order[:r.randint(1, len(order))]
            complete = len(order) == len(items)
            text_ += " order by " + ", ".join(n + r.choice(["", " desc", " asc", " nulls first", " desc nulls last"]) for n in order)
            if complete and r.random() < .5:
                text_ += f" limit {r.choice([0, 1, 10, 100])}" + (f" offset {r.randint(0, 20)}" if r.random() < .3 else "")
        else:
            complete = False
        return text_, [k for _, k in items], complete


def same(a, b, kinds):
    a, b = a.split("|"), b.split("|")
    if len(a) != len(kinds) or len(b) != len(kinds):
        return a == b
    for x, y, k in zip(a, b, kinds):
        if x == y:
            continue
        if k != "double" or "NULL" in (x, y):
            return False
        if abs(float(x) - float(y)) > 2e-6 + 1e-9 * abs(float(x)):
            return False
    return True


def split(output):
    """The lines of each query. An empty line is an empty string, so none of them is left out."""
    results = {}
    for line in output.removesuffix("\n").split("\n"):
        if line.startswith("#query "):
            current = results[int(line[7:])] = []
        elif results:
            current.append(line)
    return results


def duckdb(script):
    return subprocess.run(["duckdb", "-no-agent", "-list", "-noheader", "-nullvalue", "NULL"], input=script, capture_output=True, text=True)


class Report:
    def __init__(self):
        self.matches = 0
        self.problems = []
        self.contradictions = []  # queries where DuckDB agrees only without its optimizer
        self.failures = []  # queries that DuckDB ends with an error, such as an overflow
        self.unsupported = []  # pairs of a message and the query

    def add(self, other):
        self.matches += other.matches
        for name in ("problems", "contradictions", "failures", "unsupported"):
            getattr(self, name).extend(getattr(other, name))


def compare(want, got, kinds, complete):
    """The first rows that differ, or None."""
    if not complete:
        # By the exact values first, because the others can be rounded in another way.
        def key(row):
            pairs = list(zip(row.split("|"), kinds))
            numbers = ["%.6f" % float(x) if x != "NULL" else x for x, k in pairs if k == "double"]
            return [x for x, k in pairs if k != "double"], [n.replace("-0.000000", "0.000000") for n in numbers]
        want, got = sorted(want, key=key), sorted(got, key=key)
    for i in range(max(len(want), len(got))):
        if i >= min(len(want), len(got)) or not same(want[i], got[i], kinds):
            return f"{len(want)} rows in DuckDB, {len(got)} here, first difference in row {i}:\n  duckdb   {want[i:i + 1]}\n  umbrette {got[i:i + 1]}"
    return None


def check(seed, count, binary):
    r = random.Random(seed)
    tables = make_tables(r)
    queries = Queries(r, tables)
    texts = [queries.query() for _ in range(count)]
    script = "".join(f".print #query {i}\n{q};\n" for i, (q, _, _) in enumerate(texts))
    report = Report()
    with tempfile.TemporaryDirectory() as tmp:
        setup = ""
        for t in tables:
            path = os.path.join(tmp, t.name + ".csv")
            with open(path, "w") as file:
                file.write(t.csv())
            with open(path) as file:
                subprocess.run([binary, "create", os.path.join(tmp, "db"), t.ddl()], stdin=file, check=True, capture_output=True)
            setup += t.ddl() + ";\n"
            if t.rows:
                setup += f"copy {t.name} from '{path}' (header false, auto_detect false, quote '\"', escape '\"', delim ',', null '', allow_quoted_nulls false);\n"
        theirs = duckdb(setup + script)
        ours = subprocess.run([binary, "check", os.path.join(tmp, "db")], input=script, capture_output=True, text=True)
        if "#query 0" not in theirs.stdout:
            report.problems.append(f"seed {seed}: DuckDB: {theirs.stderr[:500]}")
            return report
        a, b = split(theirs.stdout), split(ours.stdout)
        for i, (q, kinds, complete) in enumerate(texts):
            where = f"seed {seed}, query {i}"
            want, got = a.get(i, []), b.get(i)
            if got is None:
                report.problems.append(f"{where}: umbrette ended with {ours.returncode}: {ours.stderr[:300]}\n  {q}")
                break
            if got and got[0].startswith("error: "):
                if "another result" in got[0]:
                    report.problems.append(f"{where}: {got[0]}\n  {q}")
                elif not any(x in got[0] for x in LIMITS):
                    report.unsupported.append((got[0][7:110], f"{where}: {q}"))
                continue
            difference = compare(want, got, kinds, complete)
            if difference:
                # DuckDB 2.0.1 loses a LIMIT or HAVING now and then if one side of a join is empty. That is only its
                # mistake if it says so itself without its optimizer.
                alone = duckdb(f"{setup}pragma disable_optimizer;\n.print #query 0\n{q};\n")
                if "Error" in alone.stderr:
                    report.failures.append(f"{where}: {alone.stderr.strip()[:200]}\n  {q}")
                    continue
                if compare(split(alone.stdout)[0], got, kinds, complete) is None:
                    report.contradictions.append(f"{where}: {q}")
                    continue
                report.problems.append(f"{where}: {difference}\n  {q}")
                continue
            report.matches += 1
    return report


def main():
    first, end = int(sys.argv[1]), int(sys.argv[2])
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 100
    binary = sys.argv[4] if len(sys.argv) > 4 else os.path.join(ROOT, "build/umbrette")
    total = Report()
    with ThreadPoolExecutor(4) as pool:
        for report in pool.map(lambda seed: check(seed, count, binary), range(first, end)):
            total.add(report)
    for p in total.problems[:20]:
        print(p)
    for p in total.failures[:5]:
        print("DuckDB fails:", p)
    messages = {}
    for what, example in total.unsupported:
        messages.setdefault(what, []).append(example)
    for what, examples in sorted(messages.items(), key=lambda x: -len(x[1]))[:25]:
        print(f"not supported, {len(examples)} times: {what}\n    {examples[0][:300]}")
    print(f"{total.matches} queries match DuckDB, {len(total.problems)} do not, {len(total.unsupported)} are not supported; "
          f"DuckDB contradicts itself in {len(total.contradictions)} and fails in {len(total.failures)}")
    sys.exit(1 if total.problems or total.unsupported else 0)


if __name__ == "__main__":
    main()

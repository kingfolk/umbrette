#!/bin/sh
# Generates the log of a web shop, which has little in common with TPC-H, into data/visits<thousands of visits>: keys that are
# strings, each table with a dictionary of its own, nulls in most columns, long texts, and a few visitors and pages that have
# most of the rows. The same number always gives the same data.
# usage: scripts/gen_visits.sh <thousands of visits> [path to the umbrette binary]
set -eu
size=${1:?usage: gen_visits.sh <thousands of visits> [umbrette binary]}
root=$(cd "$(dirname "$0")/.." && pwd)
bin=${2:-$root/build/umbrette}
dir=$root/data/visits$size
mkdir -p "$dir"
db=$dir/visits.duckdb
rm -rf "$db" "$db.tmp" "$dir/countries" "$dir/pages" "$dir/visitors" "$dir/campaigns" "$dir/visits" "$dir/purchases"

countries="create table countries (code varchar not null unique, name varchar not null, continent varchar not null, population bigint)"
pages="create table pages (code varchar not null unique, section varchar not null, title varchar not null, words bigint, author bigint)"
visitors="create table visitors (id bigint not null unique, email varchar not null, country varchar, birthday date, score double, plan varchar not null)"
campaigns="create table campaigns (name varchar not null unique, channel varchar not null, started date not null, ended date, budget decimal(12, 3))"
visits="create table visits (id bigint not null unique, day date not null, second bigint not null, visitor bigint, page varchar not null, country varchar, device varchar not null, campaign varchar, referrer varchar, duration bigint, bytes bigint not null, ok boolean not null)"
purchases="create table purchases (id bigint not null unique, visit bigint not null, visitor bigint not null, sku varchar not null, quantity bigint not null, price decimal(9, 2) not null, coupon varchar, bought date not null, rating double)"

duckdb -no-agent "$db.tmp" > /dev/null <<SQL
create macro u(i, salt) as hash(i * 1000003 + salt)::double / 18446744073709551616.0;       -- from 0 to 1
create macro pick(i, salt, n) as (hash(i * 1000003 + salt) % n)::bigint;
create macro skewed(i, salt, n) as ((power(n, u(i, salt))::bigint - 1) * 7919) % n;          -- a few values have most of the rows
create macro word(k) as (['sun', 'river', 'stone', 'cloud', 'maple', 'ember', 'frost', 'harbor', 'lantern', 'meadow', 'ünder', 'o''clock'])[k % 12 + 1];
create macro land(k) as chr((65 + k % 26)::integer) || chr((65 + k * 7 // 26 % 26)::integer);
$countries;
$pages;
$visitors;
$campaigns;
$visits;
$purchases;
insert into countries select land(k), 'Land of ' || word(k) || ' ' || k, (['Africa', 'Asia', 'Europe', 'North America', 'Oceania', 'South America'])[k % 6 + 1],
  case when k % 9 <> 0 then pick(k, 1, 1400000000) end from range(120) t(k);
insert into pages select 'P-' || lpad(k::varchar, 5, '0'), (['blog', 'docs', 'help', 'product', 'product', 'product', 'search', 'start'])[pick(k, 1, 8) + 1],
  'All about ' || word(pick(k, 2, 12)) || ' and ' || word(pick(k, 3, 12)) || repeat(', then ' || word(pick(k, 4, 12)), pick(k, 5, 30)) || ' (' || k || ')',
  case when pick(k, 6, 5) <> 0 then pick(k, 7, 4000) end, case when pick(k, 8, 3) <> 0 then pick(k, 9, 200) end from range(6000) t(k);
insert into visitors select k, word(pick(k, 1, 12)) || '.' || k || '@' || (['example.com', 'example.org', 'mail.example.net'])[skewed(k, 2, 3) + 1],
  case when pick(k, 3, 10) <> 0 then land(skewed(k, 4, 130)) end, case when pick(k, 5, 4) = 0 then date '1940-01-01' + pick(k, 6, 25000)::integer end,
  case when pick(k, 7, 3) <> 0 then round(u(k, 8) * 100, 3) end, (['free', 'free', 'free', 'free', 'basic', 'basic', 'team', 'enterprise'])[pick(k, 9, 8) + 1] from range($size * 100) t(k);
insert into campaigns select word(k) || '-' || (2023 + k % 3) || '-' || k, (['email', 'search', 'social', 'tv'])[pick(k, 1, 4) + 1], date '2023-12-01' + (k * 9)::integer,
  case when k % 4 <> 0 then date '2023-12-01' + (k * 9 + 10 + pick(k, 2, 60))::integer end, case when k % 7 <> 0 then pick(k, 3, 100000000)::decimal(18, 3) / 1000 end from range(80) t(k);
insert into visits select k, date '2024-01-01' + (k * 731 // ($size * 1000))::integer, pick(k, 1, 86400), case when pick(k, 2, 3) <> 0 then skewed(k, 3, $size * 100) end,
  'P-' || lpad(skewed(k, 4, 6100)::varchar, 5, '0'), case when pick(k, 5, 50) <> 0 then land(skewed(k, 6, 130)) end,
  (['phone', 'phone', 'phone', 'desktop', 'desktop', 'tablet', 'bot', 'tv'])[pick(k, 7, 8) + 1], case when pick(k, 8, 20) = 0 then word(pick(k, 9, 80)) || '-' || (2023 + pick(k, 9, 80) % 3) || '-' || pick(k, 9, 80) end,
  case when pick(k, 10, 4) <> 0 then 'https://' || word(pick(k, 11, 12)) || '.example.org/' || word(pick(k, 12, 12)) || '/' || skewed(k, 13, $size * 300) || '?q=' || repeat(word(pick(k, 14, 12)) || '+', pick(k, 15, 12)) end,
  case when pick(k, 16, 10) <> 0 then least((-60 * ln(u(k, 17) + 1e-9))::bigint, 3600) end, (power(10, 2 + u(k, 18) * 8))::bigint, pick(k, 19, 40) <> 0 from range($size * 1000) t(k);
insert into purchases select k, v.id, coalesce(v.visitor, 0), 'SKU' || skewed(k, 1, 3000), 1 + skewed(k, 2, 12), (pick(k, 3, 100000) + 99)::decimal(18, 2) / 100,
  case when pick(k, 4, 6) = 0 then 'SAVE' || pick(k, 5, 30) end, v.day + pick(k, 6, 3)::integer, case when pick(k, 7, 5) < 2 then 1 + pick(k, 8, 9) / 2 end
  from (select row_number() over (order by id) - 1 as k, id, visitor, day from visits where pick(id, 20, 12) = 0) v order by k;
SQL
mv "$db.tmp" "$db"
load() { # table, CREATE TABLE
  duckdb -no-agent -readonly "$db" -c "COPY (SELECT * FROM $1) TO '/dev/stdout' (FORMAT csv, HEADER false, USE_TMP_FILE false);" | "$bin" create "$dir" "$2"
}
load countries "$countries"
load pages "$pages"
load visitors "$visitors"
load campaigns "$campaigns"
load visits "$visits"
load purchases "$purchases"

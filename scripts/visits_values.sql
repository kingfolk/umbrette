# Queries over the tables of scripts/gen_visits.sh with parameters, each followed by the values for some runs. Few rows pass with
# some of them, and most rows with others. For `umbrette values`.

select count(*), sum(bytes) from visits where day < $1 and duration < $2
  2024-01-03 | 5
  2024-01-03 | 800
  2025-12-30 | 5
  2025-12-30 | 800
select visitor, count(*) as n from visits where day >= $1 group by visitor order by n desc, visitor limit 10
  2025-12-31
  2025-11-01
  2024-01-02
select p.section, count(*) from visits v join pages p on p.code = v.page where v.second < $1 and p.words < $2 group by p.section
  60 | 10
  60 | 4000
  86000 | 10
  86000 | 4000
select u.plan, count(*), sum(b.price) from purchases b join visitors u on u.id = b.visitor where b.bought >= $1 and u.score < $2 group by u.plan
  2025-12-31 | 1
  2025-12-31 | 99
  2024-01-02 | 1
  2024-01-02 | 99
select count(*), sum(v.bytes) from purchases b join visits v on v.id = b.visit where b.price > $1 and v.day >= $2
  1000 | 2025-12-25
  1000 | 2024-01-02
  2 | 2025-12-25
  2 | 2024-01-02
select count(*) from visitors u where u.score > $1 and exists (select * from visits v where v.visitor = u.id and v.duration > $2)
  99.9 | 700
  99.9 | 1
  1 | 700
  1 | 1
select c.channel, count(*) from visits v join campaigns c on c.name = v.campaign join visitors u on u.id = v.visitor where c.budget < $1 and u.score < $2 and v.day >= $3 group by c.channel
  2000 | 99 | 2024-01-02
  99000 | 1 | 2024-01-02
  99000 | 99 | 2025-12-30
  99000 | 99 | 2024-01-02
select page, count(*), avg(duration) from visits where visitor = $1 group by page order by 2 desc, page limit 5
  0
  7919
  12345
select count(*) from visits where country = $1 and bytes > $2
  PG | 1000000000
  LC | 1000000000
  PG | 200

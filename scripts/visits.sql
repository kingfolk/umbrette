-- What somebody might ask about the data of scripts/gen_visits.sh. It was written without a look at what umbrette supports;
-- scripts/check_visits.py compares the results with DuckDB and counts what is an error.

-- visits per day
select day, count(*), sum(bytes) from visits group by day order by day;
-- devices and how many of their requests were good
select device, count(*), avg(case when ok then 1 else 0 end) from visits group by device order by device;
-- the most popular pages with their titles
select p.code, p.section, p.title, count(*) as n from visits v join pages p on p.code = v.page group by p.code, p.section, p.title order by n desc, p.code limit 20;
-- visits per continent
select c.continent, count(*), count(distinct v.visitor) from visits v join countries c on c.code = v.country group by c.continent order by c.continent;
-- pages that nobody has seen
select p.section, count(*) from pages p where not exists (select * from visits v where v.page = p.code) group by p.section order by p.section;
-- visits to pages that do not exist
select v.page, count(*) as n from visits v left join pages p on p.code = v.page where p.code is null group by v.page order by n desc, v.page limit 20;
-- how long visits last
select device, count(duration), min(duration), max(duration), avg(duration) from visits group by device order by device;
-- visitors per month
select extract(year from day), extract(month from day), count(distinct visitor) from visits group by extract(year from day), extract(month from day) order by 1, 2;
-- visitors who came on many days
select count(*), sum(days) from (select visitor, count(distinct day) as days from visits where visitor is not null group by visitor having count(distinct day) >= 3) t;
-- visits of a campaign while it ran
select c.channel, count(*), sum(v.bytes) from visits v join campaigns c on c.name = v.campaign where v.day >= c.started and v.day <= coalesce(c.ended, date '2025-12-31') group by c.channel order by c.channel;
-- what each campaign sold
select c.name, count(*) as visits, count(b.id) as sold, sum(b.price * b.quantity) as revenue from campaigns c join visits v on v.campaign = c.name left join purchases b on b.visit = v.id group by c.name order by revenue desc nulls last, c.name limit 15;
-- revenue per plan
select u.plan, count(*), sum(b.price * b.quantity) from purchases b join visitors u on u.id = b.visitor group by u.plan order by u.plan;
-- visits from another country than the one of the visitor
select count(*) from visits v join visitors u on u.id = v.visitor where v.country <> u.country;
-- searches that lead to a section
select p.section, count(*) from visits v join pages p on p.code = v.page where v.referrer like '%?q=sun+%' group by p.section order by p.section;
-- hosts that visits come from
select substring(referrer, 9, 5) as host, count(*) from visits where referrer is not null group by substring(referrer, 9, 5) order by 2 desc, 1 limit 10;
-- visits with and without a referrer
select referrer is null, count(*) from visits group by referrer is null order by 1;
-- what those with one kind of address buy
select count(*), sum(b.price) from purchases b join visitors u on u.id = b.visitor where u.email like '%@example.org';
-- the longest titles
select code, length(title) from pages order by length(title) desc, code limit 10;
-- the best customers
select u.id, u.email, sum(b.price * b.quantity) as spent from purchases b join visitors u on u.id = b.visitor group by u.id, u.email order by spent desc, u.id limit 10;
-- revenue so far, month by month
select m, revenue, sum(revenue) over (order by m) from (select extract(year from bought) * 100 + extract(month from bought) as m, sum(price) as revenue from purchases group by 1) t order by m;
-- the three best pages of each section
select section, code, n from (select p.section, p.code, count(*) as n, row_number() over (partition by p.section order by count(*) desc, p.code) as place from visits v join pages p on p.code = v.page group by p.section, p.code) t where place <= 3 order by section, place;
-- visits and purchases per day in one list
select 'visits' as what, count(*) from visits where day = date '2024-06-01' union all select 'purchases', count(*) from purchases where bought = date '2024-06-01' order by 1;
-- well rated articles
select sku, avg(rating), count(rating) from purchases group by sku having count(rating) >= 20 order by 2 desc, sku limit 10;
-- purchases without a rating
select coupon, count(*) - count(rating), count(*) from purchases group by coupon order by coupon nulls first;
-- how old customers are
select extract(year from b.bought) - extract(year from u.birthday) as age, count(*) from purchases b join visitors u on u.id = b.visitor where u.birthday is not null group by 1 order by 1;
-- visits per hour
select floor(second / 3600) as hour, count(*) from visits group by 1 order by 1;
-- visits per day of the week
select extract(dow from day), count(*) from visits group by 1 order by 1;
-- purchases per month
select date_trunc('month', bought) as month, count(*), sum(price) from purchases group by 1 order by 1;
-- share of purchases with a coupon
select count(coupon) * 100.0 / count(*) from purchases;
-- some coupons
select coupon, sum(quantity) from purchases where coupon in ('SAVE1', 'SAVE12', 'SAVE99') group by coupon order by coupon;
-- price bands
select case when price < 100 then 'low' when price < 500 then 'middle' else 'high' end as band, count(*) from purchases group by 1 order by 1;
-- purchases above the average price of their article
select count(*) from purchases b where b.price > (select avg(x.price) from purchases x where x.sku = b.sku);
-- visits on the last day of each visitor
select count(*) from visits v join (select visitor, max(day) as last from visits group by visitor) t on t.visitor = v.visitor and t.last = v.day;
-- customers who never came with a campaign
select count(distinct b.visitor) from purchases b where not exists (select * from visits v where v.visitor = b.visitor and v.campaign is not null);
-- visits from Europe
select device, count(*) from visits where country in (select code from countries where continent = 'Europe') group by device order by device;
-- visitors from countries that are not in the list
select count(*) from visitors where country not in (select code from countries);
-- visits and visitors per country
select coalesce(a.country, b.country), a.n, b.n from (select country, count(*) as n from visits group by country) a full outer join (select country, count(*) as n from visitors group by country) b on a.country = b.country order by 1 nulls last, 2, 3;
-- traffic of everything
select sum(bytes), max(bytes), sum(bytes * duration) from visits;
-- spread of durations
select device, stddev_samp(duration) from visits group by device order by device;
-- the median of durations
select device, median(duration) from visits group by device order by device;
-- combinations of device and country
select count(*) from (select distinct device, country from visits) t;
-- sections in any case
select count(*) from pages where lower(section) = 'blog' or upper(section) = 'DOCS';
-- labels for visitors
select email || ' (' || plan || ')' from visitors where id < 5 order by 1;
-- pairs of pages of one author
select count(*) from pages a join pages b on a.author = b.author where a.code < b.code;
-- rounded prices
select coupon, round(avg(price), 2) from purchases where coupon is not null group by coupon order by coupon;
-- failures at work
select country, count(*) from visits where not ok and second between 32400 and 61200 group by country order by 2 desc, 1 nulls last limit 10;
-- the country with the most visits for each device
with n as (select device, country, count(*) as n from visits where country is not null group by device, country) select device, country, n from n where n = (select max(n) from n x where x.device = n.device) order by device, country;
-- when visitors came first
select extract(year from first), extract(month from first), count(*) from (select visitor, min(day) as first from visits where visitor is not null group by visitor) t group by 1, 2 order by 1, 2;
-- continents and devices with totals
select c.continent, v.device, count(*) from visits v join countries c on c.code = v.country group by rollup (c.continent, v.device) order by 1 nulls last, 2 nulls last;
-- visits that last at least a bit
select sum(greatest(duration, 10)) from visits;
-- budget per visit
select c.name, c.budget / count(*) from campaigns c join visits v on v.campaign = c.name group by c.name, c.budget order by c.name limit 20;
-- visits of unknown origin per channel
select c.channel, count(*) from campaigns c, visits v where v.campaign = c.name and v.country is null group by c.channel order by c.channel;
-- days between the visits of the best customer
select max(gap) from (select day - lag(day) over (order by id) as gap from visits where visitor = 0) t;
-- the last countries
select distinct country from visits order by country desc nulls last limit 5;
-- visitors at home
select u.plan, count(*) from visits v join visitors u on v.visitor = u.id and v.country = u.country group by u.plan order by u.plan;
-- first and last names of something
select device, min(country), max(campaign), min(page) from visits group by device order by device;
-- the same referrer many times
select referrer, count(*) as n from visits where referrer is not null group by referrer order by n desc, referrer limit 10;
-- a family of articles
select count(*), sum(quantity) from purchases where sku like 'SKU1%';
-- unknown countries with a name
select coalesce(country, '??') as land, count(*) from visits group by 1 order by 2 desc, 1 limit 10;
-- purchases that took a while
select count(*) from purchases b join visits v on v.id = b.visit where b.bought - v.day > 1;

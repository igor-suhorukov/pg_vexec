spread|SELECT category, count(distinct uid) n FROM categories WHERE category <> '' GROUP BY category ORDER BY n DESC LIMIT 64
skew|SELECT skewed, count(distinct uid) n FROM categories WHERE skewed <> '' GROUP BY skewed ORDER BY n DESC LIMIT 65
repeats|SELECT category, count(distinct repeated) n FROM categories WHERE category <> '' GROUP BY category ORDER BY n DESC LIMIT 64
narrow|SELECT narrow, count(distinct uid) n FROM categories WHERE narrow <> '' GROUP BY narrow ORDER BY n DESC LIMIT 10
dense|SELECT category, count(distinct uid) n FROM categories GROUP BY category ORDER BY n DESC LIMIT 65

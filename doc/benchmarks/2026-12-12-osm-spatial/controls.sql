-- SPDX-License-Identifier: Apache-2.0
-- scratch crosses each box corner to corner. mids ends inside it.
set vexec.mode=off;
create temp table tile (id int,g geometry(Geometry,4326));
insert into tile select i,st_makeenvelope(4*i,0,4*i+2,2,4326)
  from generate_series(1,2048)i;
create temp table scratch(id int,g geometry(LineString,4326));
insert into scratch select i,st_setsrid(st_makeline(st_point(4*i-1,-1),st_point(4*i+3,3)),4326)
  from generate_series(1,2048)i,generate_series(1,16) j;
create temp table mids(id int,g geometry(LineString,4326));
insert into mids select i,st_setsrid(st_makeline(st_point(4*i-1,-1),st_point(4*i+1,1)),4326)
  from generate_series(1,2048)i,generate_series(1,16) j;
create temp table pt (id int,g geometry(Point,4326));
insert into pt select i,st_setsrid(st_point(4*i+1,1),4326)
  from generate_series(1,2048)i,generate_series(1,16) j;
analyze tile;
analyze scratch;
analyze mids;
analyze pt;

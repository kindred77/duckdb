SET threads=1; SET max_execution_time=5000;
CREATE TABLE ascending AS SELECT (i//5)::BIGINT k,i::BIGINT v FROM range(300000) r(i);
CREATE TABLE descending AS SELECT (59999-i//5)::BIGINT k,i::BIGINT v FROM range(300000) r(i);
CREATE TABLE permuted AS SELECT ((i*37)%60000)::BIGINT k,i::BIGINT v FROM range(300000) r(i);
SELECT 'ascending' distribution,row_group_id,segment_id,start,count,stats,has_updates,persistent FROM pragma_storage_info('ascending') WHERE column_id=0 AND segment_type='BIGINT' UNION ALL SELECT 'descending' distribution,row_group_id,segment_id,start,count,stats,has_updates,persistent FROM pragma_storage_info('descending') WHERE column_id=0 AND segment_type='BIGINT' UNION ALL SELECT 'permuted' distribution,row_group_id,segment_id,start,count,stats,has_updates,persistent FROM pragma_storage_info('permuted') WHERE column_id=0 AND segment_type='BIGINT' ORDER BY distribution,start;

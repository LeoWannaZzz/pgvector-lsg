# Test LSG reloptions, physical format lifecycle, and WAL replay.
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node_primary = PostgreSQL::Test::Cluster->new('hnsw_lsg_format_primary');
my $node_replica;

sub index_result
{
	my ($node, $table, $index) = @_;
	my $explain = $node->safe_psql('postgres', qq(
		SET enable_seqscan = off;
		EXPLAIN (COSTS OFF) SELECT id FROM $table ORDER BY v <-> '[0,0,0]' LIMIT 10;
	));
	like($explain, qr/Index Scan using $index/, "$index is used");

	return $node->safe_psql('postgres', qq(
		SET enable_seqscan = off;
		SELECT id FROM $table ORDER BY v <-> '[0,0,0]' LIMIT 10;
	));
}

sub element_tuple_length
{
	my ($node, $index) = @_;

	# Decode the generic page line pointers and return the element tuple size.
	# ItemIdData uses the same 15/2/15 bit layout on supported PostgreSQL
	# platforms; get_raw_page byte offsets are zero based here.
	return $node->safe_psql('postgres', qq(
		WITH raw AS (
			SELECT get_raw_page('$index', 1) AS page
		), items AS (
			SELECT page,
				get_byte(page, 24 + 4 * i) +
				(get_byte(page, 25 + 4 * i) << 8) +
				(get_byte(page, 26 + 4 * i) << 16) +
				(get_byte(page, 27 + 4 * i) << 24) AS word
			FROM raw,
			LATERAL generate_series(0,
				((get_byte(page, 12) + 256 * get_byte(page, 13) - 24) / 4) - 1) AS i
		)
		SELECT min((word >> 17) & 32767)
		FROM items
		WHERE ((word >> 15) & 3) = 1
			AND get_byte(page, word & 32767) = 1;
	));
}

sub metapage_format
{
	my ($node, $index) = @_;

	# HnswMetaPageData starts after the 24-byte page header. Native HNSW keeps
	# the upstream metapage length; only LSG stores the optional feature tail.
	return $node->safe_psql('postgres', qq(
		WITH raw AS (
			SELECT get_raw_page('$index', 0) AS page
		)
		SELECT
			(get_byte(page, 28) +
			 (get_byte(page, 29) << 8) +
			 (get_byte(page, 30) << 16) +
			 (get_byte(page, 31) << 24))::text || ':' ||
			CASE WHEN get_byte(page, 12) + 256 * get_byte(page, 13) >= 56
				THEN (get_byte(page, 52) +
					  (get_byte(page, 53) << 8) +
					  (get_byte(page, 54) << 16) +
					  (get_byte(page, 55) << 24))::text
				ELSE '0'
			END
		FROM raw;
	));
}

sub element_trailer_signature
{
	my ($node, $index) = @_;

	# All lifecycle tables use vector(3). Its 92-byte tuple base is followed
	# by the 8-byte avgdis trailer, then any MAXALIGN padding.
	return $node->safe_psql('postgres', qq(
		WITH raw AS (
			SELECT get_raw_page('$index', 1) AS page
		), items AS (
			SELECT page,
				get_byte(page, 24 + 4 * i) +
				(get_byte(page, 25 + 4 * i) << 8) +
				(get_byte(page, 26 + 4 * i) << 16) +
				(get_byte(page, 27 + 4 * i) << 24) AS word
			FROM raw,
			LATERAL generate_series(0,
				((get_byte(page, 12) + 256 * get_byte(page, 13) - 24) / 4) - 1) AS i
		), trailers AS (
			SELECT word & 32767 AS item_offset,
				substring(page FROM (word & 32767) + 93 FOR 8) AS trailer
			FROM items
			WHERE ((word >> 15) & 3) = 1
				AND get_byte(page, word & 32767) = 1
		)
		SELECT count(*) FILTER (
				WHERE trailer <> decode('0000000000000000', 'hex')) || ':' ||
			md5(string_agg(encode(trailer, 'hex'), '' ORDER BY item_offset))
		FROM trailers;
	));
}

sub wait_for_replay
{
	my $application_name = $node_replica->name;
	my $query = "SELECT pg_current_wal_lsn() <= replay_lsn FROM pg_stat_replication WHERE application_name = '$application_name';";
	$node_primary->poll_query_until('postgres', $query)
	  or die 'timed out while waiting for the compatibility replica to catch up';
}

sub test_replay
{
	my ($table, $index) = @_;

	wait_for_replay();
	my $primary_result = index_result($node_primary, $table, $index);
	my $replica_result = index_result($node_replica, $table, $index);
	is($replica_result, $primary_result, "$index WAL replay result matches");
}

$node_primary->init(allows_streaming => 1);
$node_primary->append_conf('postgresql.conf', qq(
	max_parallel_maintenance_workers = 2
	max_parallel_workers = 4
));
$node_primary->start;
$node_primary->safe_psql('postgres', 'CREATE EXTENSION vector;');
$node_primary->safe_psql('postgres', 'CREATE EXTENSION pageinspect;');

my $backup_name = 'hnsw_lsg_format_backup';
$node_primary->backup($backup_name);
$node_replica = PostgreSQL::Test::Cluster->new('hnsw_lsg_format_replica');
$node_replica->init_from_backup($node_primary, $backup_name,
	has_streaming => 1);
$node_replica->start;

$node_primary->safe_psql('postgres', qq(
	CREATE TABLE hnsw_lsg_format_native (id integer, v vector(3));
	INSERT INTO hnsw_lsg_format_native
		SELECT i, ARRAY[i % 101, i % 103, i % 107]
		FROM generate_series(1, 2000) i;
	SET max_parallel_maintenance_workers = 0;
	CREATE INDEX hnsw_lsg_format_native_idx ON hnsw_lsg_format_native
		USING hnsw (v vector_l2_ops);

	CREATE TABLE hnsw_lsg_format_lsg_serial (id integer, v vector(3));
	INSERT INTO hnsw_lsg_format_lsg_serial SELECT * FROM hnsw_lsg_format_native;
	SET max_parallel_maintenance_workers = 0;
	CREATE INDEX hnsw_lsg_format_lsg_serial_idx ON hnsw_lsg_format_lsg_serial
		USING hnsw (v vector_l2_ops)
		WITH (use_lsg = true, lsg_alpha = 0.5, lsg_top_k = 10);
));

my $native_options = $node_primary->safe_psql('postgres',
	"SELECT coalesce(array_to_string(reloptions, ','), '<defaults>') FROM pg_class WHERE relname = 'hnsw_lsg_format_native_idx';");
is($native_options, '<defaults>', 'native HNSW uses default reloptions');

my $lsg_options = $node_primary->safe_psql('postgres',
	"SELECT array_to_string(reloptions, ',') FROM pg_class WHERE relname = 'hnsw_lsg_format_lsg_serial_idx';");
is($lsg_options, 'use_lsg=true,lsg_alpha=0.5,lsg_top_k=10',
	'LSG reloptions are index-local');
is(metapage_format($node_primary, 'hnsw_lsg_format_native_idx'), '1:0',
	'native metapage keeps the upstream format and no physical features');
is(metapage_format($node_primary, 'hnsw_lsg_format_lsg_serial_idx'), '1:1',
	'LSG metapage stores the optional avgdis feature');

index_result($node_primary, 'hnsw_lsg_format_native', 'hnsw_lsg_format_native_idx');
index_result($node_primary, 'hnsw_lsg_format_lsg_serial', 'hnsw_lsg_format_lsg_serial_idx');
my $native_tuple_length = element_tuple_length($node_primary,
	'hnsw_lsg_format_native_idx');
my $lsg_tuple_length = element_tuple_length($node_primary,
	'hnsw_lsg_format_lsg_serial_idx');
is($lsg_tuple_length, $native_tuple_length + 8,
	'only the LSG physical format has the 8-byte avgdis trailer');
my $initial_trailer_signature = element_trailer_signature($node_primary,
	'hnsw_lsg_format_lsg_serial_idx');
like($initial_trailer_signature, qr/^[1-9][0-9]*:/,
	'LSG tuples persist nonzero avgdis trailer values');

$node_primary->safe_psql('postgres', qq(
	CREATE TABLE hnsw_lsg_format_lsg_parallel (id integer, v vector(3));
	INSERT INTO hnsw_lsg_format_lsg_parallel
		SELECT i, ARRAY[i % 109, i % 113, i % 127]
		FROM generate_series(1, 10000) i;
));

my ($ret, $stdout, $stderr) = $node_primary->psql('postgres', qq(
	ALTER TABLE hnsw_lsg_format_lsg_parallel SET (parallel_workers = 2);
	SET client_min_messages = DEBUG1;
	SET min_parallel_table_scan_size = 1;
	SET max_parallel_maintenance_workers = 2;
	SET maintenance_work_mem = '8MB';
	CREATE INDEX hnsw_lsg_format_lsg_parallel_idx ON hnsw_lsg_format_lsg_parallel
		USING hnsw (v vector_l2_ops)
		WITH (use_lsg = true, lsg_alpha = 0.5, lsg_top_k = 10);
	ALTER TABLE hnsw_lsg_format_lsg_parallel RESET (parallel_workers);
));
is($ret, 0, $stderr);
like($stderr, qr/using \d+ parallel workers/,
	'LSG build used parallel workers');
like($stderr, qr/hnsw graph no longer fits into maintenance_work_mem/,
	'LSG build continued through the on-disk phase');
unlike($stderr, qr/Not enough memory for sampling nodes/,
	'parallel LSG sampling nodes were not silently omitted');
index_result($node_primary, 'hnsw_lsg_format_lsg_parallel',
	'hnsw_lsg_format_lsg_parallel_idx');
is(element_tuple_length($node_primary, 'hnsw_lsg_format_lsg_parallel_idx'),
	$native_tuple_length + 8, 'on-disk parallel LSG tuples retain the trailer');
is(metapage_format($node_primary, 'hnsw_lsg_format_lsg_parallel_idx'), '1:1',
	'on-disk parallel LSG retains the independent metapage feature');

$node_primary->safe_psql('postgres', qq(
	CREATE TABLE hnsw_lsg_validation_lsg_too_small (id integer, v vector(3));
	INSERT INTO hnsw_lsg_validation_lsg_too_small
		SELECT i, ARRAY[i % 11, i % 13, i % 17]
		FROM generate_series(1, 999) i;
));
($ret, $stdout, $stderr) = $node_primary->psql('postgres', qq(
	SET max_parallel_maintenance_workers = 0;
	CREATE INDEX hnsw_lsg_validation_lsg_too_small_idx ON hnsw_lsg_validation_lsg_too_small
		USING hnsw (v vector_l2_ops)
		WITH (use_lsg = true, lsg_alpha = 0.5, lsg_top_k = 10);
));
isnt($ret, 0, 'LSG build rejects fewer than 1000 non-NULL vectors');
like($stderr, qr/LSG index requires at least 1000 non-NULL vectors/);
is($node_primary->safe_psql('postgres',
	"SELECT to_regclass('hnsw_lsg_validation_lsg_too_small_idx') IS NULL;"),
	't', 'failed LSG build leaves no index relation');

$node_primary->safe_psql('postgres', qq(
	CREATE TABLE hnsw_lsg_validation_lsg_workspace (id integer, v vector(3));
	INSERT INTO hnsw_lsg_validation_lsg_workspace
		SELECT i, ARRAY[i % 101, i % 103, i % 107]
		FROM generate_series(1, 60000) i;
));
($ret, $stdout, $stderr) = $node_primary->psql('postgres', qq(
	SET max_parallel_maintenance_workers = 0;
	SET maintenance_work_mem = '8MB';
	CREATE INDEX hnsw_lsg_validation_lsg_workspace_idx ON hnsw_lsg_validation_lsg_workspace
		USING hnsw (v vector_l2_ops)
		WITH (use_lsg = true, lsg_top_k = 500);
));
isnt($ret, 0, 'oversized exact KNN workspace fails explicitly');
like($stderr, qr/LSG exact KNN workspace requires/);
like($stderr, qr/Increase maintenance_work_mem or reduce lsg_top_k/);

$node_primary->safe_psql('postgres', qq(
	INSERT INTO hnsw_lsg_format_lsg_serial VALUES (2001, '[1,2,3]');
	DELETE FROM hnsw_lsg_format_lsg_serial WHERE id = 17;
	VACUUM hnsw_lsg_format_lsg_serial;
));
index_result($node_primary, 'hnsw_lsg_format_lsg_serial',
	'hnsw_lsg_format_lsg_serial_idx');
my $pre_restart_trailer_signature = element_trailer_signature($node_primary,
	'hnsw_lsg_format_lsg_serial_idx');

$node_primary->safe_psql('postgres',
	'ALTER INDEX hnsw_lsg_format_native_idx SET (use_lsg = true);');
($ret, $stdout, $stderr) = $node_primary->psql('postgres', qq(
	SET enable_seqscan = off;
	SELECT id FROM hnsw_lsg_format_native ORDER BY v <-> '[0,0,0]' LIMIT 1;
));
isnt($ret, 0, 'ALTER does not silently convert the physical format');
like($stderr, qr/physical format does not match the use_lsg reloption/);
like($stderr, qr/REINDEX/);

$node_primary->safe_psql('postgres',
	'REINDEX INDEX hnsw_lsg_format_native_idx;');
index_result($node_primary, 'hnsw_lsg_format_native', 'hnsw_lsg_format_native_idx');
$node_primary->safe_psql('postgres',
	'ALTER INDEX hnsw_lsg_format_native_idx SET (use_lsg = false);');
($ret, $stdout, $stderr) = $node_primary->psql('postgres', qq(
	SET enable_seqscan = off;
	SELECT id FROM hnsw_lsg_format_native ORDER BY v <-> '[0,0,0]' LIMIT 1;
));
isnt($ret, 0, 'reverse physical format change also requires REINDEX');
like($stderr, qr/physical format does not match the use_lsg reloption/);
$node_primary->safe_psql('postgres',
	'REINDEX INDEX hnsw_lsg_format_native_idx;');

$node_primary->restart;
index_result($node_primary, 'hnsw_lsg_format_native', 'hnsw_lsg_format_native_idx');
index_result($node_primary, 'hnsw_lsg_format_lsg_serial',
	'hnsw_lsg_format_lsg_serial_idx');
index_result($node_primary, 'hnsw_lsg_format_lsg_parallel',
	'hnsw_lsg_format_lsg_parallel_idx');
is(element_tuple_length($node_primary, 'hnsw_lsg_format_lsg_serial_idx'),
	$lsg_tuple_length, 'LSG physical tuple format survives restart');
is(element_trailer_signature($node_primary, 'hnsw_lsg_format_lsg_serial_idx'),
	$pre_restart_trailer_signature,
	'avgdis trailer values are restored unchanged after restart');
is(metapage_format($node_primary, 'hnsw_lsg_format_lsg_serial_idx'), '1:1',
	'metapage version and features survive restart');

test_replay('hnsw_lsg_format_native', 'hnsw_lsg_format_native_idx');
test_replay('hnsw_lsg_format_lsg_serial', 'hnsw_lsg_format_lsg_serial_idx');
test_replay('hnsw_lsg_format_lsg_parallel', 'hnsw_lsg_format_lsg_parallel_idx');
wait_for_replay();
is(element_trailer_signature($node_replica, 'hnsw_lsg_format_lsg_serial_idx'),
	$pre_restart_trailer_signature,
	'avgdis trailer values match after WAL replay');
is(metapage_format($node_replica, 'hnsw_lsg_format_lsg_serial_idx'), '1:1',
	'metapage version and features match after WAL replay');

done_testing();

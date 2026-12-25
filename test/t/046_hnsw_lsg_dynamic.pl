# Test LSG dynamic maintenance, entry-point replacement, restart, and WAL.
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node_primary = PostgreSQL::Test::Cluster->new('hnsw_lsg_dynamic_primary');
my $node_replica;

# These two values describe vector(3), rather than duplicating a raw trailer
# byte position throughout the test. HnswElementTupleData::data starts at byte
# 72 and vector(3) occupies 20 bytes, so the optional trailer starts at 92.
my $element_data_offset = 72;
my $vector_size = 20;
my $trailer_offset = $element_data_offset + $vector_size;

sub element_rows
{
	my ($node, $index, $has_trailer) = @_;
	my $trailer = $has_trailer
	  ? "encode(substring(page FROM item_offset + "
	  . ($trailer_offset + 1)
	  . " FOR 8), 'hex')"
	  : "'<none>'";

	return $node->safe_psql('postgres', qq(
		WITH blocks AS (
			SELECT blkno, get_raw_page('$index', blkno) AS page
			FROM generate_series(
				1,
				(pg_relation_size('$index') /
				 current_setting('block_size')::integer)::integer - 1
			) AS blkno
		), items AS (
			SELECT blkno, page, i + 1 AS offno,
				get_byte(page, 24 + 4 * i) +
					(get_byte(page, 25 + 4 * i) << 8) +
					(get_byte(page, 26 + 4 * i) << 16) +
					(get_byte(page, 27 + 4 * i) << 24) AS word
			FROM blocks,
			LATERAL generate_series(0,
				((get_byte(page, 12) + 256 * get_byte(page, 13) - 24) / 4) - 1
			) AS i
		), elements AS (
			SELECT blkno, offno, page, word & 32767 AS item_offset,
				(word >> 17) & 32767 AS item_length
			FROM items
			WHERE ((word >> 15) & 3) = 1
				AND get_byte(page, word & 32767) = 1
		)
		SELECT blkno || ':' || offno || ':' ||
			get_byte(page, item_offset + 1) || ':' ||
			get_byte(page, item_offset + 2) || ':' || item_length || ':' ||
			$trailer
		FROM elements
		ORDER BY blkno, offno;
	));
}

sub lsg_snapshot
{
	my ($node, $index) = @_;
	my $rows = element_rows($node, $index, 1);
	my @elements;

	for my $line (split /\n/, $rows)
	{
		next if $line eq '';
		my ($blkno, $offno, $level, $deleted, $length, $hex) =
		  split /:/, $line;
		push @elements,
		  {
			location => "$blkno:$offno",
			level => 0 + $level,
			deleted => 0 + $deleted,
			length => 0 + $length,
			avgdis => unpack('d', pack('H*', $hex)),
			hex => $hex,
		  };
	}

	return \@elements;
}

sub live_lsg_stats
{
	my ($node, $index) = @_;
	my $elements = lsg_snapshot($node, $index);
	my @live = grep { !$_->{deleted} } @$elements;
	my @l0 = grep { $_->{level} == 0 } @live;
	my @l1 = grep { $_->{level} >= 1 } @live;
	my @nonzero = grep { $_->{avgdis} != 0 } @live;

	return {
		live => scalar @live,
		l0 => scalar @l0,
		l1 => scalar @l1,
		nonzero => scalar @nonzero,
		max_l1_avgdis => @l1
		  ? (sort { $b <=> $a } map { $_->{avgdis} } @l1)[0]
		  : undef,
		elements => $elements,
	};
}

sub entry_location
{
	my ($node, $index) = @_;

	return $node->safe_psql('postgres', qq(
		WITH raw AS (SELECT get_raw_page('$index', 0) AS page)
		SELECT
			(get_byte(page, 40) + (get_byte(page, 41) << 8) +
			 (get_byte(page, 42) << 16) + (get_byte(page, 43) << 24))::text
			|| ':' ||
			(get_byte(page, 44) + (get_byte(page, 45) << 8))::text
		FROM raw;
	));
}

sub entry_heap_tid
{
	my ($node, $index) = @_;

	return $node->safe_psql('postgres', qq(
		WITH meta_raw AS (
			SELECT get_raw_page('$index', 0) AS page
		), meta AS (
			SELECT
				get_byte(page, 40) + (get_byte(page, 41) << 8) +
					(get_byte(page, 42) << 16) +
					(get_byte(page, 43) << 24) AS blkno,
				get_byte(page, 44) + (get_byte(page, 45) << 8) AS offno
			FROM meta_raw
		), entry_raw AS (
			SELECT meta.*, get_raw_page('$index', blkno) AS page
			FROM meta
		), item AS (
			SELECT page,
				get_byte(page, 24 + 4 * (offno - 1)) +
					(get_byte(page, 25 + 4 * (offno - 1)) << 8) +
					(get_byte(page, 26 + 4 * (offno - 1)) << 16) +
					(get_byte(page, 27 + 4 * (offno - 1)) << 24) AS word
			FROM entry_raw
		), tuple_offset AS (
			SELECT page, word & 32767 AS pos FROM item
		)
		SELECT '(' ||
			(((get_byte(page, pos + 4) +
			   (get_byte(page, pos + 5) << 8)) * 65536) +
			  get_byte(page, pos + 6) +
			   (get_byte(page, pos + 7) << 8)) || ',' ||
			(get_byte(page, pos + 8) +
			 (get_byte(page, pos + 9) << 8)) || ')'
		FROM tuple_offset;
	));
}

sub assert_entry_is_max_l1
{
	my ($node, $index, $name) = @_;
	my $stats = live_lsg_stats($node, $index);
	my $location = entry_location($node, $index);
	my ($entry) = grep {
		!$_->{deleted} && $_->{location} eq $location
	} @{$stats->{elements}};

	ok(defined $entry, "$name is a live element");
	is($entry->{level}, 1, "$name remains on L1");
	my $scale = abs($stats->{max_l1_avgdis}) + 1;
	cmp_ok(abs($entry->{avgdis} - $stats->{max_l1_avgdis}), '<',
		1e-12 * $scale, "$name has the largest stored L1 avgdis");
}

sub index_result_count
{
	my ($node, $name) = @_;
	my $explain = $node->safe_psql('postgres', qq(
		SET enable_seqscan = off;
		EXPLAIN (COSTS OFF)
		SELECT id FROM hnsw_lsg_dynamic_data
		ORDER BY v <-> '[0,0,0]' LIMIT 10;
	));
	like($explain, qr/Index Scan using hnsw_lsg_dynamic_idx/,
		"$name uses the LSG index");

	return $node->safe_psql('postgres', qq(
		SET enable_seqscan = off;
		SELECT count(*) FROM (
			SELECT id FROM hnsw_lsg_dynamic_data
			ORDER BY v <-> '[0,0,0]' LIMIT 10
		) AS results;
	));
}

sub dynamic_insert_self_hits
{
	my ($node) = @_;
	my $hits = 0;
	my $queries = 0;

	for (my $id = 1050; $id <= 5950; $id += 100)
	{
		my $x = 1000000 + $id * 1000;
		my $y = 1000000 + $id * 2000;
		my $z = 1000000 + $id * 3000;
		my $actual = $node->safe_psql('postgres', qq(
			SET enable_seqscan = off;
			SET hnsw.ef_search = 1000;
			SELECT id FROM hnsw_lsg_dynamic_data
			ORDER BY v <-> '[$x,$y,$z]' LIMIT 1;
		));
		if ($actual eq "$id")
		{
			$hits++;
		}
		else
		{
			diag("runtime INSERT self-query expected id=$id, returned id=$actual");
		}
		$queries++;
	}

	return "$hits:$queries";
}

sub wait_for_replay
{
	my $application_name = $node_replica->name;
	my $query = "SELECT pg_current_wal_lsn() <= replay_lsn FROM pg_stat_replication WHERE application_name = '$application_name';";
	$node_primary->poll_query_until('postgres', $query)
	  or die 'timed out while waiting for the LSG replica to catch up';
}

$node_primary->init(allows_streaming => 1);
$node_primary->start;
$node_primary->safe_psql('postgres', 'CREATE EXTENSION vector;');
$node_primary->safe_psql('postgres', 'CREATE EXTENSION pageinspect;');

my $backup_name = 'hnsw_lsg_dynamic_backup';
$node_primary->backup($backup_name);
$node_replica = PostgreSQL::Test::Cluster->new('hnsw_lsg_dynamic_replica');
$node_replica->init_from_backup($node_primary, $backup_name,
	has_streaming => 1);
$node_replica->start;

$node_primary->safe_psql('postgres', qq(
	CREATE TABLE hnsw_lsg_dynamic_data
		(id integer PRIMARY KEY, v vector(3));
	INSERT INTO hnsw_lsg_dynamic_data
		SELECT i, ARRAY[i, i * 2, i * 3]
		FROM generate_series(1, 1000) AS i;
	CREATE INDEX hnsw_lsg_dynamic_idx ON hnsw_lsg_dynamic_data
		USING hnsw (v vector_l2_ops)
		WITH (use_lsg = true, lsg_alpha = 0.5, lsg_top_k = 10);
));

my $initial = live_lsg_stats($node_primary, 'hnsw_lsg_dynamic_idx');
is($initial->{live}, 1000, 'initial LSG build has one live element per vector');
is($initial->{l1}, 100, '1000-vector static build creates the 100-node L1 minimum');
is($initial->{nonzero}, 1000, 'initial L0 and L1 elements persist avgdis');
assert_entry_is_max_l1($node_primary, 'hnsw_lsg_dynamic_idx',
	'initial LSG entry point');
my $initial_entry = entry_location($node_primary,
	'hnsw_lsg_dynamic_idx');

$node_primary->safe_psql('postgres', qq(
	INSERT INTO hnsw_lsg_dynamic_data
		SELECT i, ARRAY[1000000 + i * 1000,
						1000000 + i * 2000,
						1000000 + i * 3000]
		FROM generate_series(1001, 6000) AS i;
));
my $after_insert = live_lsg_stats($node_primary,
	'hnsw_lsg_dynamic_idx');
is($after_insert->{live}, 6000, 'incremental INSERT persists every new element');
is($after_insert->{nonzero}, 6000,
	'incremental L0 and L1 elements persist nonzero avgdis');
my $dynamic_l1 = $after_insert->{l1} - $initial->{l1};
cmp_ok($dynamic_l1, '>=', 20,
	'independent Bernoulli inserts add a nontrivial number of L1 elements');
cmp_ok($dynamic_l1, '<=', 100,
	'independent Bernoulli L1 count stays in a broad non-flaky 1% range');
isnt(entry_location($node_primary, 'hnsw_lsg_dynamic_idx'), $initial_entry,
	'a distant incremental L1 element updates the entry point');
assert_entry_is_max_l1($node_primary, 'hnsw_lsg_dynamic_idx',
	'incremental LSG entry point');
is(index_result_count($node_primary, 'incremental INSERT query'), '10',
	'query succeeds after incremental INSERT');
is(dynamic_insert_self_hits($node_primary), '50:50',
	'LSG disk search reaches sampled runtime INSERT elements');

$node_primary->safe_psql('postgres', qq(
	UPDATE hnsw_lsg_dynamic_data
	SET v = '[9000000,18000000,27000000]' WHERE id = 6000;
	VACUUM hnsw_lsg_dynamic_data;
));
my $after_update = live_lsg_stats($node_primary,
	'hnsw_lsg_dynamic_idx');
is($after_update->{live}, 6000,
	'UPDATE creates one replacement element after VACUUM removes the old version');
is($after_update->{nonzero}, 6000,
	'UPDATE replacement reuses the complete LSG INSERT path');

$node_primary->safe_psql('postgres', qq(
	DELETE FROM hnsw_lsg_dynamic_data WHERE id = 10;
	VACUUM hnsw_lsg_dynamic_data;
));
my $after_delete = live_lsg_stats($node_primary,
	'hnsw_lsg_dynamic_idx');
is($after_delete->{live}, 5999,
	'DELETE plus VACUUM removes one live graph element');
is($after_delete->{nonzero}, 5999,
	'VACUUM preserves avgdis on every remaining live element');

my $deleted_entry = entry_location($node_primary,
	'hnsw_lsg_dynamic_idx');
my $entry_tid = entry_heap_tid($node_primary, 'hnsw_lsg_dynamic_idx');
my $deleted_id = $node_primary->safe_psql('postgres',
	"DELETE FROM hnsw_lsg_dynamic_data WHERE ctid = '$entry_tid'::tid RETURNING id;");
like($deleted_id, qr/^\d+$/, 'located and deleted the heap row for the LSG entry point');
$node_primary->safe_psql('postgres', 'VACUUM hnsw_lsg_dynamic_data;');
isnt(entry_location($node_primary, 'hnsw_lsg_dynamic_idx'), $deleted_entry,
	'VACUUM replaces a deleted LSG entry point');
assert_entry_is_max_l1($node_primary, 'hnsw_lsg_dynamic_idx',
	'VACUUM replacement entry point');

$node_primary->safe_psql('postgres',
	'REINDEX INDEX hnsw_lsg_dynamic_idx;');
my $after_reindex = live_lsg_stats($node_primary,
	'hnsw_lsg_dynamic_idx');
is($after_reindex->{live}, 5998,
	'REINDEX rebuilds all remaining distinct vectors');
is($after_reindex->{l1}, 100,
	'REINDEX restores the static 1%/minimum sampling rule');
is($after_reindex->{nonzero}, 5998,
	'REINDEX recomputes nonzero avgdis for all live elements');
assert_entry_is_max_l1($node_primary, 'hnsw_lsg_dynamic_idx',
	'REINDEX entry point');

$node_primary->safe_psql('postgres', qq(
	CREATE TABLE hnsw_native_dynamic (id integer, v vector(3));
	CREATE INDEX hnsw_native_dynamic_idx ON hnsw_native_dynamic
		USING hnsw (v vector_l2_ops);
	INSERT INTO hnsw_native_dynamic
		SELECT i, ARRAY[i, i, i] FROM generate_series(1, 25) AS i;
));
my @native_lengths = map { (split /:/)[4] }
	grep { $_ ne '' }
	split /\n/, element_rows($node_primary, 'hnsw_native_dynamic_idx', 0);
ok(@native_lengths > 0, 'native HNSW stores live element tuples');
my $alignment = $node_primary->safe_psql('postgres',
	'SELECT max_data_alignment FROM pg_control_init();');
my $native_size = int(($trailer_offset + $alignment - 1) / $alignment) * $alignment;
is(scalar(grep { $_ != $native_size } @native_lengths), 0,
	'native vector(3) HNSW tuples have no LSG trailer');

$node_primary->safe_psql('postgres',
	'ALTER INDEX hnsw_native_dynamic_idx SET (use_lsg = true);');
my ($ret, $stdout, $stderr) = $node_primary->psql('postgres', qq(
	SET enable_seqscan = off;
	SELECT id FROM hnsw_native_dynamic ORDER BY v <-> '[0,0,0]' LIMIT 1;
));
isnt($ret, 0, 'format mismatch remains an explicit failure');
like($stderr, qr/physical format does not match the use_lsg reloption/);
$node_primary->safe_psql('postgres',
	'ALTER INDEX hnsw_native_dynamic_idx SET (use_lsg = false);');

# Start a large INSERT after the marker, then VACUUM concurrently. The
# existing update-lock barrier must let both operations finish safely.
my $concurrent_delete_count = $node_primary->safe_psql('postgres', qq(
	WITH deleted AS (
		DELETE FROM hnsw_lsg_dynamic_data WHERE id BETWEEN 20 AND 29
		RETURNING 1
	)
	SELECT count(*) FROM deleted;
));
my $insert_session = $node_primary->background_psql('postgres');
$insert_session->query_until(qr/insert_ready/, qq(
	SELECT 'insert_ready';
	INSERT INTO hnsw_lsg_dynamic_data
		SELECT i, ARRAY[20000000 + i * 1000,
						30000000 + i * 2000,
						40000000 + i * 3000]
		FROM generate_series(7001, 9000) AS i;
));
$node_primary->safe_psql('postgres', 'VACUUM hnsw_lsg_dynamic_data;');
ok($insert_session->quit,
	'concurrent LSG INSERT and VACUUM sessions both finish');
my $after_concurrency = live_lsg_stats($node_primary,
	'hnsw_lsg_dynamic_idx');
is($after_concurrency->{live}, 5998 - $concurrent_delete_count + 2000,
	'concurrent INSERT and VACUUM preserve the expected live element count');
is($after_concurrency->{nonzero}, $after_concurrency->{live},
	'concurrent maintenance preserves every live avgdis trailer');
assert_entry_is_max_l1($node_primary, 'hnsw_lsg_dynamic_idx',
	'entry point after concurrent maintenance');

my $pre_restart_entry = entry_location($node_primary,
	'hnsw_lsg_dynamic_idx');
my $pre_restart_stats = "$after_concurrency->{live}:$after_concurrency->{l1}:$after_concurrency->{nonzero}";
$node_primary->restart;
my $post_restart = live_lsg_stats($node_primary,
	'hnsw_lsg_dynamic_idx');
is("$post_restart->{live}:$post_restart->{l1}:$post_restart->{nonzero}",
	$pre_restart_stats, 'dynamic element levels and trailers survive restart');
is(entry_location($node_primary, 'hnsw_lsg_dynamic_idx'),
	$pre_restart_entry, 'dynamic entry point survives restart');
is(index_result_count($node_primary, 'post-restart query'), '10',
	'query succeeds after restart');
wait_for_replay();
my $replica_stats = live_lsg_stats($node_replica,
	'hnsw_lsg_dynamic_idx');
is("$replica_stats->{live}:$replica_stats->{l1}:$replica_stats->{nonzero}",
	"$post_restart->{live}:$post_restart->{l1}:$post_restart->{nonzero}",
	'dynamic element levels and trailers match after WAL replay');
is(entry_location($node_replica, 'hnsw_lsg_dynamic_idx'),
	entry_location($node_primary, 'hnsw_lsg_dynamic_idx'),
	'dynamic metapage entry point matches after WAL replay');
is(index_result_count($node_replica, 'replica query'),
	index_result_count($node_primary, 'primary WAL comparison query'),
	'primary and replica LSG query counts match');
done_testing();

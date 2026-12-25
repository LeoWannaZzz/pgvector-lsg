# Optional independent page-level checks. Requires Python 3 and psycopg 3.
use strict;
use warnings FATAL => 'all';
use IPC::Run qw(run);
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

sub snapshot
{
	my ($node, $mode) = @_;
	my $output;
	my @command = ('python3', 'test/gate/047_hnsw_lsg_ondisk_correctness.py',
		$mode, $node->connstr('postgres'), $node->data_dir);

	run \@command, '>', \$output
	  or die "Independent LSG page check failed on " . $node->name;
	return $output;
}

my $primary = PostgreSQL::Test::Cluster->new('debug_lsg_primary');
$primary->init(allows_streaming => 1, extra => ['--encoding=UTF8', '--no-locale']);
$primary->start;
$primary->safe_psql('postgres', 'CREATE EXTENSION vector; CREATE EXTENSION pageinspect;');
$primary->backup('debug_lsg_backup');
my $replica = PostgreSQL::Test::Cluster->new('debug_lsg_replica');
$replica->init_from_backup($primary, 'debug_lsg_backup', has_streaming => 1);
$replica->start;

my $before = snapshot($primary, 'setup');
ok(length($before) > 0, 'independent LSG insert and page checks passed');
$primary->restart;
ok(snapshot($primary, 'read') eq $before, 'normalized LSG pages survive restart');
$primary->wait_for_catchup($replica);
ok(snapshot($replica, 'read') eq $before, 'replica replays the same LSG graph');
$replica->stop;
$primary->stop;
done_testing();

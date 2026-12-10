#!/usr/bin/perl
# A stand-in for "wpa_cli -p DIR -i IF <command> ..." for scripts/test-wifi-netns.sh: just enough of wpa_supplicant's
# network list and status for lancap-wifi. State in $FAKE_WPA (a directory):
#   nets       one network per line: id<TAB>key=value<TAB>key=value...
#   home       what the home network does on reassociate/select: ok | wrong_key | not_found | no_dhcp | down (no daemon)
#   status     made by this script (the current connection)
#   log        every command, one per line (passwords replaced by *)
use strict;
use warnings;

my $d = $ENV{FAKE_WPA} or die "FAKE_WPA not set\n";
shift @ARGV while @ARGV && $ARGV[0] =~ /^-[pi]$/ && shift @ARGV;   # -p DIR -i IF
my @a = @ARGV;
sub rd { my ($f) = @_; open(my $h, '<', "$d/$f") or return ''; local $/; my $s = <$h>; close($h); return $s // '' }
sub wr { my ($f, $s) = @_; open(my $h, '>', "$d/$f.tmp") or die; print $h $s; close($h); rename("$d/$f.tmp", "$d/$f") }
my $home = rd('home'); chomp $home; $home ||= 'ok';
exit 1 if $home eq 'down';
{ my @l = @a; $l[3] = '*' if @l > 3 && $l[0] eq 'set_network' && $l[2] eq 'psk'; open(my $h, '>>', "$d/log") or die; print $h "@l\n"; close($h) }

my (@ids, %n);
for (split /\n/, rd('nets')) {
	my ($id, @kv) = split /\t/;
	next unless defined $id && length $id;
	push @ids, $id;
	$n{$id} = { map { /^([^=]+)=(.*)$/ ? ($1 => $2) : () } @kv };
}
sub save { wr('nets', join('', map { my $id = $_; "$id\t" . join("\t", map { "$_=$n{$id}{$_}" } sort keys %{ $n{$id} }) . "\n" } @ids)) }
sub text_ssid { my ($s) = @_; return $s =~ /^"(.*)"$/ ? $1 : pack('H*', $s) }
sub connect_to {   # what happens when wpa_supplicant picks a network
	my @try = grep { !$n{$_}{disabled} } @ids;
	my ($ap) = grep { ($n{$_}{mode} // '') eq '2' } @try;
	if (defined $ap) {
		wr('status', "wpa_state=COMPLETED\nmode=AP\nssid=" . text_ssid($n{$ap}{ssid}) . "\nip_address=10.77.0.1\n");
		return;
	}
	# a pad's profile (priority 10) behaves as "home" says; the image's profile (no priority) always fails in these tests
	my ($pad) = grep { ($n{$_}{priority} // '') eq '10' } @try;
	unless (defined $pad && $home ne 'not_found' && $home ne 'wrong_key') {
		$n{$pad}{temp} = 1 if defined $pad && $home eq 'wrong_key';
		save();
		wr('status', "wpa_state=SCANNING\n");
		return;
	}
	my $ssid = text_ssid($n{$pad}{ssid});
	wr('status', $home eq 'no_dhcp' ? "wpa_state=COMPLETED\nmode=station\nssid=$ssid\n"
		: "wpa_state=COMPLETED\nmode=station\nssid=$ssid\nip_address=192.168.77.5\n");
}

my $c = shift @a // '';
if ($c eq 'ping') { print "PONG\n" }
elsif ($c eq 'status') { print rd('status') || "wpa_state=SCANNING\n" }
elsif ($c eq 'list_networks') {
	print "network id / ssid / bssid / flags\n";
	for my $id (@ids) {
		my $f = $n{$id}{disabled} ? '[DISABLED]' : '';
		$f .= '[TEMP-DISABLED]' if $n{$id}{temp};
		print "$id\t" . text_ssid($n{$id}{ssid} // '""') . "\tany\t$f\n";
	}
}
elsif ($c eq 'add_network') { my $id = 0; $id++ while exists $n{$id}; push @ids, $id; $n{$id} = { disabled => 1 }; save(); print "$id\n" }
elsif ($c eq 'set_network') {
	my ($id, $k, $v) = @a;
	exit(print "FAIL\n") unless defined $v && exists $n{$id};
	$n{$id}{$k} = $v;
	save();
	print "OK\n";
}
elsif ($c eq 'get_network') {
	my ($id, $k) = @a;
	exit(print "FAIL\n") unless defined $k && exists $n{$id} && defined $n{$id}{$k};
	print $n{$id}{$k};
}
elsif ($c eq 'remove_network') { my ($id) = @a; @ids = grep { $_ ne $id } @ids; delete $n{$id}; save(); print "OK\n" }
elsif ($c eq 'enable_network') {
	my ($id) = @a;
	for (($id // '') eq 'all' ? @ids : ($id)) { next unless exists $n{$_}; delete $n{$_}{disabled}; delete $n{$_}{temp} }
	save();
	print "OK\n";
}
elsif ($c eq 'select_network') {
	my ($id) = @a;
	exit(print "FAIL\n") unless exists $n{$id};
	for (@ids) { if ($_ eq $id) { delete $n{$_}{disabled} } else { $n{$_}{disabled} = 1 } }
	save();
	connect_to();
	print "OK\n";
}
elsif ($c eq 'reassociate') { connect_to(); print "OK\n" }
elsif ($c eq 'scan_results') {
	print "bssid / frequency / signal level / flags / ssid\n";
	print "00:11:22:33:44:55\t2437\t-50\t[WPA2-PSK-CCMP][ESS]\tHomeNet\n" unless $home eq 'not_found';
}
else { print "UNKNOWN COMMAND\n" }

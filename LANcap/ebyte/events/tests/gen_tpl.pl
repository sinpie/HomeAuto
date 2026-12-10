# Reference outputs of the Perl daemon's own tpl_fill (taken from its source) for random template cases:
#   perl gen_tpl.pl <lancap-events> > tpl.txt     lines: tpl oref nref flip expected  (hex; expected "-" = undef)
use strict;
use warnings;
my $src = do { local $/; open(my $f, '<', $ARGV[0]) or die "$ARGV[0]: $!\n"; <$f> };
$src =~ /^(sub tpl_fill \{.*?^\})/ms or die "tpl_fill not found\n";
eval "$1; 1" or die $@;
srand(20261209);
sub rb { join '', map { chr int rand 256 } 1 .. $_[0] }
for my $i (1 .. 400) {
	my $L = 4 + int rand 60;
	my $oref = "\x08" . chr(int rand 4) . rb($L - 2);
	my $nref = $oref;
	for (1 .. 1 + int rand 3) {   # runs that differ
		my $a = int rand $L;
		my $n = 1 + int rand 12;
		$n = $L - $a if $a + $n > $L;
		substr($nref, $a, $n) = rb($n);
	}
	$nref .= 'x' if $i % 37 == 0;   # another length now and then
	my $tpl = "\x08" . chr(int rand 4) . rb(int rand 8);
	for (1 .. 1 + int rand 3) {   # pieces of the old reference inside the template
		my $a = int rand $L;
		my $n = 4 + int rand 16;
		$n = $L - $a if $a + $n > $L;
		$tpl .= substr($oref, $a, $n) . rb(int rand 6);
	}
	my $flip = $i % 2;
	my $out = tpl_fill($tpl, $oref, $nref, $flip);
	print join(' ', map { unpack('H*', $_) } $tpl, $oref, $nref), " $flip ", defined $out ? unpack('H*', $out) : '-', "\n";
}

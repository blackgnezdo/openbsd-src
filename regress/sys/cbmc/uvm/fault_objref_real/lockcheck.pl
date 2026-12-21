#!/usr/bin/perl
# Instrument uvm_fault.c or uvm_aobj.c for the lock-discipline check of
# uvm/fault_objref_real (see run.sh and harness.c, LD_*): each access to
# state that U or P (the other threads of the model) change gets wrapped
# in a call that asserts R holds what protects it.
#   ufi->entry->F, ufi.entry->F	LD_ENTRY: the map locked
#   X->timestamp			LD_MAP: the map locked
#   X->vmobjlock, X->pgops, X->memt,
#   X->uo_refs			LD_OBJ: the object pinned
#   X->pg_flags			LD_PG: the object locked
# usage: perl lockcheck.pl < in.c > out.c
use strict;
use warnings;

my $base = qr/(?:[A-Za-z_]\w*(?:->|\.))*[A-Za-z_]\w*/;
while (my $l = <STDIN>) {
	$l =~ s/\b(ufi(?:->|\.)entry)->/LD_ENTRY($1)->/g;
	$l =~ s/(?<![\w>.])($base)->timestamp\b/LD_MAP($1)->timestamp/g;
	$l =~ s/(?<![\w>.])($base)->(vmobjlock|pgops|memt|uo_refs)\b/LD_OBJ($1)->$2/g;
	$l =~ s/(?<![\w>.])(aobj)->u_obj\.vmobjlock\b/LD_OBJ(&$1->u_obj)->vmobjlock/g;
	$l =~ s/(?<![\w>.])($base)->pg_flags\b/LD_PG($1)->pg_flags/g;
	print $l;
}

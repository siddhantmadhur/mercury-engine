#!/usr/bin/env perl
use strict;
use warnings;
use File::Find;
use File::Temp qw(tempfile);

my $search_dir = $ARGV[0] // '.';

my %exclude_dirs = map { $_ => 1 } qw(
  .git
  build
  third_party
  docs
  bin
);
 
my $target_header = <<'END_HEADER';
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

END_HEADER
#------

$target_header =~ s/\r?\n/\n/g;
$target_header =~ s/\n*\z/\n\n/;

find(\&process_file, $search_dir);

sub process_file {

  if (-d $_) {
    if ($exclude_dirs{$_}) {
      $File::Find::prune = 1;
    }
    return 1;
  }

  # skip symlinks, directories, and files that aren't source code
  return if -l $_;
  return unless -f $_;
  return unless /\.(?:c|cc|h|rs|as|py|js|ts)\z/i;

  my $file = $_;

  # reading file into memory
  open(my $in, "<", $file) or do {
    warn "Could not open '$File::Find::name' for reading: $!\n";
    return; 
  };

  my $content = do { local $/; <$in> } // '';
  close($in);

  (my $normalized = $content) =~ s/\r\n/\n/g;
  if (index($normalized, $target_header) == 0) {
    return;
  }

  my @st = stat($file);
  my $orig_mode = @st ? ($st[2] & 07777) : undef;

  my ($out, $tmp_path) = eval {
    tempfile("$file.tmp.XXXXXX", DIR => '.', UNLINK => 0);
  };
  if (!$out) {
    warn "Could not open temp file for '$File::Find::name': " . ($@ || $!) . "\n";
    return;
  }

  print $out $target_header, $content;
  if (!close($out) || (defined($orig_mode) && !chmod($orig_mode, $tmp_path)) ||
      !rename($tmp_path, $file)) {
    unlink($tmp_path);
    warn "Could not update '$File::Find::name': $!\n";
    return;
  }

  print "Updated: $File::Find::name...\n";
}


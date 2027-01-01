#!/usr/bin/perl
# Save papd.conf

#    Netatalk Webmin Module
#    Copyright (C) 2024-2025 Daniel Markstedt <daniel@mindani.net>
#
#    This program is free software; you can redistribute it and/or modify
#    it under the terms of the GNU General Public License as published by
#    the Free Software Foundation; either version 2 of the License, or
#    (at your option) any later version.
#
#    This program is distributed in the hope that it will be useful,
#    but WITHOUT ANY WARRANTY; without even the implied warranty of
#    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#    GNU General Public License for more details.

use strict;
use warnings;
require 'netatalk-lib.pl';
our (%config, %in);

require_post('index.cgi?tab=ddp');
&ReadParse();

my @printers = split(/\r?\n/, $in{'papd'});
my $papd_fh;
&open_lock_tempfile($papd_fh, ">$config{'papd_c'}");

foreach my $p (@printers) {
    &print_tempfile($papd_fh, $p, "\n");
}

&close_tempfile($papd_fh);
&redirect("index.cgi?tab=ddp");

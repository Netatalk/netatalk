#!/usr/bin/perl
#
# Netatalk Webmin Module
# Copyright (C) 2013 Ralph Boehme <sloowfranklin@gmail.com>
# Copyright (C) 2023-2025 Daniel Markstedt <daniel@mindani.net>
#
# This program is free software; you can redistribute it and/or
# modify it under the terms of the GNU General Public License
# as published by the Free Software Foundation; either version 2
# of the License, or (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
#

use strict;
use warnings;
require 'netatalk-lib.pl';
our (%in, %text);

ui_print_header(undef, $text{users_title}, "", "configs", 1, 1);

&ReadParse();

sub get_connected_users {
    my @found;
    if (open(my $fh, '-|', 'ps', 'aux')) {
        while (my $line = <$fh>) {
            chomp $line;
            my @columns = split /\s+/, $line;

            # Pick only lines that are afpd processes not owned by root
            if (    defined $columns[10]
                 && $columns[10] =~ m/afpd/
                 && defined $columns[0]
                 && $columns[0] ne "root"
                 && defined $columns[1]
                 && $columns[1] =~ /\A\d+\z/) {
                # Columns with index: 0=username, 1=PID, 8=date
                push @found, [$columns[0], $columns[1], $columns[8] // ''];
            }
        }
        close($fh);
    }
    return @found;
}

my @users = get_connected_users();

if (defined $in{kill} && $in{kill} ne '') {
    if (($ENV{'REQUEST_METHOD'} // '') ne 'POST') {
        print "<h4>" . html_escape($text{'errmsg_post_required'}) . "</h4>\n";
    } elsif ($in{kill} =~ /\A(\d+)\z/ && grep { $_->[1] eq $1 } @users) {
        my $pid = $1;
        if (kill('TERM', $pid)) {
            print "<h4>$text{'users_disconnect_success'}</h4>\n";
            @users = get_connected_users();
        } else {
            print "<h4>$text{'users_disconnect_fail'}</h4>\n";
        }
    } else {
        print "<h4>$text{'users_disconnect_fail'}</h4>\n";
    }
}

print "<p>", &text('users_connected_users', scalar(@users)), "</p>\n";
print &ui_columns_start(
                        [
                         $text{'users_table_user'},
                         $text{'users_table_connected'},
                         $text{'users_table_pid'},
                         $text{'users_table_action'}
                        ],
                        undef,
                        0,
                        undef,
                        undef
);
foreach my $user (sort { $a->[0] cmp $b->[0] || $a->[1] <=> $b->[1] } @users) {
    print &ui_columns_row(
                          [
                           html_escape($user->[0]),
                           html_escape($user->[2]),
                           html_escape($user->[1]),
                           &ui_form_start('show_users.cgi', 'POST')
                           . &ui_hidden('kill', $user->[1])
                           . &ui_form_end([[undef, $text{'users_button_disconnect'}]])
                          ]
    );
}
print &ui_columns_end();

ui_print_footer("index.cgi", $text{'edit_return'});

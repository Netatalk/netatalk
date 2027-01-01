#!/usr/bin/perl
#
# Copyright (c) 2026 Netatalk contributors
#
#  This program is free software; you can redistribute it and/or modify
#  it under the terms of the GNU General Public License as published by
#  the Free Software Foundation; either version 2 of the License, or
#  (at your option) any later version.
#
#  This program is distributed in the hope that it will be useful,
#  but WITHOUT ANY WARRANTY; without even the implied warranty of
#  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#  GNU General Public License for more details.
#
# Unit tests for Webmin module CGI endpoints in contrib/webmin_module/:
# verifies compilation, HTML escaping, POST enforcement, PID/daemon/tab
# allowlisting, and config line-injection defenses.
#
# usage: perl test_webmin_cgi.t PATH/TO/contrib/webmin_module

use strict;
use warnings;
use Config     qw(%Config);
use File::Spec ();
use File::Temp ();
use Test::More;

my $webmin_dir = shift @ARGV or BAIL_OUT('the path of contrib/webmin_module is needed');
$webmin_dir = File::Spec->rel2abs($webmin_dir);
-d $webmin_dir or BAIL_OUT("missing webmin directory: $webmin_dir");
my $perl_bin = File::Spec->file_name_is_absolute($^X) ? $^X : $Config{perlpath};

my $tmp      = File::Temp::tempdir(CLEANUP => 1);
my $mock_dir = File::Spec->catdir($tmp, 'mock');
my $bin_dir  = File::Spec->catdir($tmp, 'bin');
mkdir $mock_dir or BAIL_OUT("mkdir $mock_dir: $!");
mkdir $bin_dir  or BAIL_OUT("mkdir $bin_dir: $!");

sub spew {
    my ($path, $content) = @_;
    open(my $fh, '>', $path) or BAIL_OUT("open $path: $!");
    print {$fh} $content;
    close $fh or BAIL_OUT("close $path: $!");
    return;
}

sub slurp {
    my ($path) = @_;
    open(my $fh, '<', $path) or return '';
    local $/;
    return scalar <$fh>;
}

# Minimal WebminCore stub implementing the API used by contrib/webmin_module
spew(File::Spec->catfile($mock_dir, 'WebminCore.pm'), <<'EOF');
package WebminCore;
use strict;
use warnings;
use Exporter 'import';
use File::Spec ();

our (%config, %in, %text, $module_name);

our @EXPORT = qw(
    %config
    %in
    %text
    $module_name
    init_config
    ReadParse
    html_escape
    has_command
    text
    redirect
    find_byname
    icons_table
    select_all_link
    select_invert_link
    ui_print_header
    ui_print_footer
    ui_form_start
    ui_form_end
    ui_select
    ui_submit
    ui_hidden
    ui_textbox
    ui_textarea
    ui_checkbox
    ui_filebox
    ui_table_start
    ui_table_row
    ui_table_end
    ui_tabs_start
    ui_tabs_start_tab
    ui_tabs_end_tab
    ui_tabs_end
    ui_columns_start
    ui_columns_row
    ui_checked_columns_row
    ui_columns_end
    ui_links_row
    ui_buttons_start
    ui_buttons_row
    ui_buttons_end
    ui_hr
    user_chooser_button
    read_file_contents
    open_lock_tempfile
    print_tempfile
    close_tempfile
    copy_source_dest
    lock_file
    unlock_file
);

sub init_config {
    $module_name = 'netatalk';
    %config = (
        afp_conf             => $ENV{TEST_AFP_CONF},
        atalk_c              => $ENV{TEST_ATALK_CONF},
        extmap_c             => $ENV{TEST_EXTMAP_CONF},
        papd_c               => $ENV{TEST_PAPD_CONF},
        netatalk_d           => $ENV{TEST_NETATALK_D},
        atalkd_d             => '/nonexistent/atalkd',
        papd_d               => '/nonexistent/papd',
        timelord_d           => '/nonexistent/timelord',
        a2boot_d             => '/nonexistent/a2boot',
        restart_netatalk     => $ENV{TEST_RESTART_CMD} // 'true',
        hide_service_controls => 1,
    );
    %text = ();
    if (defined $ENV{TEST_LANG_FILE} && open(my $fh, '<', $ENV{TEST_LANG_FILE})) {
        while (my $line = <$fh>) {
            chomp $line;
            if ($line =~ /^([^=]+)=(.*)$/) {
                $text{$1} = $2;
            }
        }
        close $fh;
    }
    return;
}

sub _urldecode {
    my ($s) = @_;
    $s =~ tr/+/ /;
    $s =~ s/%([0-9A-Fa-f]{2})/chr(hex($1))/eg;
    return $s;
}

sub ReadParse {
    %in = ();
    my $raw = '';
    if (($ENV{REQUEST_METHOD} // '') eq 'POST') {
        local $/;
        $raw = <STDIN> // '';
    } else {
        $raw = $ENV{QUERY_STRING} // '';
    }
    for my $pair (split /&/, $raw) {
        next unless length $pair;
        my ($k, $v) = split /=/, $pair, 2;
        $k = _urldecode($k // '');
        $v = _urldecode($v // '');
        if (exists $in{$k}) {
            $in{$k} .= "\0" . $v;
        } else {
            $in{$k} = $v;
        }
    }
    return;
}

sub html_escape {
    my ($s) = @_;
    return '' unless defined $s;
    $s =~ s/&/&amp;/g;
    $s =~ s/</&lt;/g;
    $s =~ s/>/&gt;/g;
    $s =~ s/"/&quot;/g;
    $s =~ s/'/&#39;/g;
    return $s;
}

sub has_command {
    my ($cmd) = @_;
    return undef unless defined $cmd && length $cmd;
    if (File::Spec->file_name_is_absolute($cmd)) {
        return (-x $cmd && !-d $cmd) ? $cmd : undef;
    }
    for my $dir (File::Spec->path()) {
        my $candidate = File::Spec->catfile($dir, $cmd);
        return $candidate if -x $candidate && !-d $candidate;
    }
    return undef;
}

sub text {
    my ($key, @args) = @_;
    my $val = $text{$key} // $key;
    for my $i (0 .. $#args) {
        my $n = $i + 1;
        $val =~ s/\$$n/$args[$i]/g;
    }
    return $val;
}

sub redirect {
    my ($url) = @_;
    print "Location: $url\n\n";
    return;
}

sub find_byname { return 0; }
sub icons_table { return; }
sub select_all_link { return ''; }
sub select_invert_link { return ''; }

sub ui_print_header {
    my ($sub, $title) = @_;
    print "Content-type: text/html\n\n";
    print "<html><head><title>" . html_escape($title // '') . "</title></head><body>\n";
    print "<div class='sub'>" . ($sub // '') . "</div>\n" if defined $sub;
    return;
}

sub ui_print_footer {
    my ($url, $label) = @_;
    print "<a href=\"" . html_escape($url // '') . "\">" . html_escape($label // '') . "</a>\n";
    print "</body></html>\n";
    return;
}

sub ui_form_start {
    my ($action, $method) = @_;
    return "<form action=\"" . html_escape($action) . "\" method=\"" . html_escape($method // 'get') . "\">\n";
}

sub ui_form_end { return "</form>\n"; }
sub ui_select   { return "<select></select>\n"; }
sub ui_submit   { return "<input type=\"submit\">\n"; }
sub ui_hidden   { my ($n, $v) = @_; return "<input type=\"hidden\" name=\"" . html_escape($n) . "\" value=\"" . html_escape($v // '') . "\">\n"; }
sub ui_textbox  { my ($n, $v) = @_; return "<input type=\"text\" name=\"" . html_escape($n) . "\" value=\"" . html_escape($v // '') . "\">\n"; }
sub ui_textarea { my ($n, $v) = @_; return "<textarea name=\"" . html_escape($n) . "\">" . html_escape($v // '') . "</textarea>\n"; }
sub ui_checkbox { return ''; }
sub ui_filebox  { my ($n, $v) = @_; return "<input type=\"text\" name=\"" . html_escape($n) . "\" value=\"" . html_escape($v // '') . "\">\n"; }
sub ui_table_start { return "<table>\n"; }
sub ui_table_row   { my ($l, $v) = @_; return "<tr><td>" . ($l // '') . "</td><td>" . ($v // '') . "</td></tr>\n"; }
sub ui_table_end   { return "</table>\n"; }
sub ui_tabs_start  { my (undef, undef, $def) = @_; return "<div data-default-tab=\"" . html_escape($def // '') . "\">\n"; }
sub ui_tabs_start_tab { return "<div>\n"; }
sub ui_tabs_end_tab   { return "</div>\n"; }
sub ui_tabs_end       { return "</div>\n"; }
sub ui_columns_start  { return "<table>\n"; }
sub ui_columns_row    { my ($cols) = @_; return "<tr>" . join('', map { "<td>" . ($_ // '') . "</td>" } @{$cols}) . "</tr>\n"; }
sub ui_checked_columns_row { my ($cols) = @_; return ui_columns_row($cols); }
sub ui_columns_end    { return "</table>\n"; }
sub ui_links_row      { return ''; }
sub ui_buttons_start  { return ''; }
sub ui_buttons_row    { return ''; }
sub ui_buttons_end    { return ''; }
sub ui_hr             { return "<hr>\n"; }
sub user_chooser_button { return ''; }

sub read_file_contents {
    my ($path) = @_;
    open(my $fh, '<', $path) or return '';
    local $/;
    return scalar <$fh>;
}

sub open_lock_tempfile {
    open($_[0], $_[1]) or die "open $_[1]: $!";
    return;
}

sub print_tempfile {
    my ($fh, @rest) = @_;
    print {$fh} @rest;
    return;
}

sub close_tempfile {
    close($_[0]);
    return;
}

sub copy_source_dest {
    my ($src, $dst) = @_;
    open(my $in,  '<', $src) or return 0;
    open(my $out, '>', $dst) or return 0;
    local $/;
    print {$out} <$in>;
    close $in;
    close $out;
    return 1;
}

sub lock_file   { return 1; }
sub unlock_file { return 1; }

1;
EOF

# Fake binaries for PATH
my $fake_asip = File::Spec->catfile($bin_dir, 'asip-status');
spew($fake_asip, "#!$perl_bin\nprint qq{Server: </textarea><script>alert(1)</script>\\n};\n");
chmod 0755, $fake_asip or BAIL_OUT("chmod $fake_asip: $!");

my $fake_ps = File::Spec->catfile($bin_dir, 'ps');
spew($fake_ps, "#!$perl_bin\n" . <<'EOF');
print "USER       PID %CPU %MEM    VSZ   RSS TTY      STAT START   TIME COMMAND\n";
print "root         1  0.0  0.0      0     0 ?        Ss   Jan01   0:00 /sbin/init\n";
print "alice<b>  99999 0.0  0.0      0     0 ?        S    Jan01   0:00 /usr/sbin/afpd\n";
EOF
chmod 0755, $fake_ps or BAIL_OUT("chmod $fake_ps: $!");

my $fake_netatalk = File::Spec->catfile($bin_dir, 'netatalk');
spew($fake_netatalk, "#!$perl_bin\nprint qq{netatalk 4.6.2 - Netatalk AFP server daemon\\n};\n");
chmod 0755, $fake_netatalk or BAIL_OUT("chmod $fake_netatalk: $!");

my $ctrl_marker = File::Spec->catfile($tmp,     'ctrl-marker');
my $fake_ctrl   = File::Spec->catfile($bin_dir, 'restart-netatalk');
spew($fake_ctrl, "#!$perl_bin\nopen my \$fh, '>', q{$ctrl_marker}; print {\$fh} 'ok'; close \$fh;\n");
chmod 0755, $fake_ctrl or BAIL_OUT("chmod $fake_ctrl: $!");

my $afp_conf    = File::Spec->catfile($tmp, 'afp.conf');
my $atalk_conf  = File::Spec->catfile($tmp, 'atalkd.conf');
my $extmap_conf = File::Spec->catfile($tmp, 'extmap.conf');
my $papd_conf   = File::Spec->catfile($tmp, 'papd.conf');

sub reset_configs {
    spew($afp_conf, <<'EOF');
[Global]

[Preset<img src=x>]
read only = yes

[Vol<script>]
path = /srv/vol<b>
vol preset = Preset<img src=x>
vol size limit = 100' onclick='alert(1)
EOF
    spew($atalk_conf,  "eth0 -router -phase 2 -net 1-10 -addr 1.1 -zone \"Zone<script>\"\n");
    spew($extmap_conf, ".txt TEXT ttxt\n");
    spew($papd_conf,   "LaserWriter:\n");
    return;
}

sub urlencode {
    my ($s) = @_;
    $s =~ s/([^A-Za-z0-9_.~-])/sprintf('%%%02X', ord($1))/eg;
    return $s;
}

sub run_cgi {
    my ($script, %opts) = @_;
    my $method  = $opts{method} // 'GET';
    my $params  = $opts{params} // {};
    my $encoded = join('&', map { urlencode($_) . '=' . urlencode($params->{$_}) } sort keys %{$params});

    local %ENV = %ENV;
    $ENV{PATH}             = $bin_dir . ':' . ($ENV{PATH} // '/usr/bin:/bin');
    $ENV{REQUEST_METHOD}   = $method;
    $ENV{QUERY_STRING}     = $method eq 'GET' ? $encoded : '';
    $ENV{TEST_AFP_CONF}    = $afp_conf;
    $ENV{TEST_ATALK_CONF}  = $atalk_conf;
    $ENV{TEST_EXTMAP_CONF} = $extmap_conf;
    $ENV{TEST_PAPD_CONF}   = $papd_conf;
    $ENV{TEST_NETATALK_D}  = $fake_netatalk;
    $ENV{TEST_RESTART_CMD} = $fake_ctrl;
    $ENV{TEST_LANG_FILE}   = File::Spec->catfile($webmin_dir, 'lang', 'en');

    my $body_file = File::Spec->catfile($tmp, 'post-body');
    spew($body_file, $method eq 'POST' ? $encoded : '');

    my $pid = open(my $fh, '-|');
    defined $pid or BAIL_OUT("fork failed: $!");
    if ($pid == 0) {
        open(STDIN,  '<',  $body_file) or die "stdin: $!";
        open(STDERR, '>&', \*STDOUT);
        exec {$perl_bin} ($perl_bin, "-I$mock_dir", "-I$webmin_dir", File::Spec->catfile($webmin_dir, $script));
        die "exec failed: $!";
    }
    local $/;
    my $out = <$fh> // '';
    close $fh;
    return ($? >> 8, $out);
}

reset_configs();

# 1. Syntax check all hardened Perl scripts under use warnings
for my $file (
              qw(
                  netatalk-lib.pl control.cgi delete_atalk.cgi delete_sections.cgi
                  edit_atalk.cgi edit_global_section.cgi edit_vol_section.cgi index.cgi
                  save_atalk.cgi save_extmap.cgi save_global_section.cgi save_print.cgi
                  save_vol_section.cgi server_status.cgi show_users.cgi
              )
) {
    my $pid = open(my $fh, '-|');
    defined $pid or BAIL_OUT("fork failed: $!");
    if ($pid == 0) {
        open(STDERR, '>&', \*STDOUT);
        exec {$perl_bin} ($perl_bin, '-c', "-I$mock_dir", "-I$webmin_dir", File::Spec->catfile($webmin_dir, $file));
        die "exec failed: $!";
    }
    local $/;
    my $out = <$fh> // '';
    close $fh;
    is($? >> 8, 0, "$file compiles cleanly") or diag($out);
}

# 2. server_status.cgi escapes HTML/textarea breakout in asip-status output
{
    my ($rc, $out) = run_cgi('server_status.cgi');
    is($rc, 0, 'server_status.cgi exits cleanly');
    unlike($out, qr/<script>/i, 'server_status.cgi escapes raw <script> tag');
    like( $out, qr/&lt;\/textarea&gt;&lt;script&gt;alert\(1\)&lt;\/script&gt;/,
          'server_status.cgi HTML-escapes textarea breakout payload');
}

# 3. show_users.cgi enforces POST, allowlists afpd PIDs, and escapes usernames
{
    my ($rc, $out) = run_cgi('show_users.cgi', method => 'GET', params => {kill => '1'});
    is($rc, 0, 'show_users.cgi GET kill exits cleanly');
    like($out, qr/must be submitted via POST/, 'show_users.cgi rejects GET kill');
    unlike($out, qr/alice<b>/, 'show_users.cgi escapes HTML in username');
    like($out, qr/alice&lt;b&gt;/, 'show_users.cgi prints escaped username');

    ($rc, $out) = run_cgi('show_users.cgi', method => 'POST', params => {kill => '1'});
    is($rc, 0, 'show_users.cgi POST kill non-afpd PID exits cleanly');
    like($out, qr/Could not disconnect user!/, 'show_users.cgi refuses to kill non-afpd PID 1');

    ($rc, $out) = run_cgi('show_users.cgi', method => 'POST', params => {kill => '-1'});
    is($rc, 0, 'show_users.cgi POST kill negative PID exits cleanly');
    like($out, qr/Could not disconnect user!/, 'show_users.cgi refuses negative PID');
}

# 4. control.cgi allowlists action and daemon
{
    unlink $ctrl_marker;
    my ($rc, $out) = run_cgi('control.cgi', method => 'GET', params => {action => 'netatalk', daemon => 'd'});
    is($rc, 0, 'control.cgi invalid key exits cleanly');
    like($out, qr/Invalid service control action or daemon/, 'control.cgi rejects arbitrary config key lookup');
    ok(!-e $ctrl_marker, 'control.cgi did not run command on invalid params');

    ($rc, $out) = run_cgi('control.cgi', method => 'GET', params => {action => 'restart', daemon => 'netatalk'});
    is($rc, 0, 'control.cgi valid action/daemon exits cleanly');
    ok(-e $ctrl_marker, 'control.cgi executed configured restart_netatalk command');
    like($out, qr/^Location: index\.cgi$/m, 'control.cgi redirects to index.cgi');
}

# 5. index.cgi escapes config values and sanitizes tab
{
    my ($rc, $out) = run_cgi('index.cgi', method => 'GET', params => {tab => 'evil"><script>'});
    is($rc, 0, 'index.cgi exits cleanly');
    like($out, qr/data-default-tab="fileserver"/, 'index.cgi sanitizes invalid tab to fileserver');
    unlike($out, qr/<script>/i,    'index.cgi emits no raw <script> tags');
    unlike($out, qr/<img src=x>/i, 'index.cgi emits no raw <img> tags from preset names');
    like($out, qr/Vol&lt;script&gt;/,  'index.cgi escapes volume name');
    like($out, qr{/srv/vol&lt;b&gt;},  'index.cgi escapes volume path');
    like($out, qr/Zone&lt;script&gt;/, 'index.cgi escapes AppleTalk zone');
}

# 6. POST enforcement on state-changing save/delete CGIs
for my $cgi (
             qw(
                 delete_sections.cgi delete_atalk.cgi save_vol_section.cgi
                 save_global_section.cgi save_atalk.cgi save_extmap.cgi save_print.cgi
             )
) {
    reset_configs();
    my $before_afp   = slurp($afp_conf);
    my $before_atalk = slurp($atalk_conf);
    my $before_ext   = slurp($extmap_conf);
    my $before_papd  = slurp($papd_conf);

    my ($rc, $out) =
      run_cgi($cgi, method => 'GET', params => {section_index => '1', extmap => 'bad', papd => 'bad', name => 'X'});
    is($rc, 0, "$cgi GET exits cleanly");
    like($out, qr/must be submitted via POST/, "$cgi rejects GET requests");
    is(slurp($afp_conf),    $before_afp,   "$cgi GET leaves afp.conf untouched");
    is(slurp($atalk_conf),  $before_atalk, "$cgi GET leaves atalkd.conf untouched");
    is(slurp($extmap_conf), $before_ext,   "$cgi GET leaves extmap.conf untouched");
    is(slurp($papd_conf),   $before_papd,  "$cgi GET leaves papd.conf untouched");
}

# 7. Tab redirect sanitization and newline injection rejection
{
    reset_configs();
    my ($rc, $out) =
      run_cgi(
              'save_vol_section.cgi',
              method => 'POST',
              params => {
                         action => 'new_volume',
                         tab    => "fileserver\r\nSet-Cookie: evil=1",
                         name   => 'CleanVol',
                         p_path => '/srv/clean',
              },
      );
    is($rc, 0, 'save_vol_section.cgi POST exits cleanly');
    like($out, qr/^Location: index\.cgi\?tab=fileserver$/m, 'save_vol_section.cgi sanitizes invalid tab redirect');

    ($rc, $out) =
      run_cgi(
              'save_vol_section.cgi',
              method => 'POST',
              params => {
                         action => 'new_volume',
                         name   => 'InjectedVol',
                         p_path => "/srv/a\npreexec = id",
              },
      );
    is($rc, 0, 'save_vol_section.cgi rejects newline injection cleanly');
    like($out, qr/must not contain line breaks/, 'newline injection in afp.conf parameter value is rejected');
    unlike(slurp($afp_conf), qr/preexec = id/, 'injected directive was not written to afp.conf');

    ($rc, $out) =
      run_cgi(
              'save_atalk.cgi',
              method => 'POST',
              params => {
                         atalk_iface => "eth1\neth2",
                         atalk_zone  => "My\"Zone\ninjected",
              },
      );
    is($rc, 0, 'save_atalk.cgi POST exits cleanly');
    my $atalk_after = slurp($atalk_conf);
    like(
          $atalk_after,
          qr/^eth1eth2 -zone "MyZoneinjected"[ \t]*$/m,
          'save_atalk.cgi writes sanitized interface and zone to atalkd.conf'
    );
    unlike($atalk_after, qr/^eth2/m,     'save_atalk.cgi strips newlines from atalkd.conf entries');
    unlike($atalk_after, qr/^injected/m, 'save_atalk.cgi strips newlines from zone');
}

# 8. edit_atalk.cgi and edit_vol_section.cgi parameter validation and attribute escaping
{
    reset_configs();
    my ($rc, $out) = run_cgi('edit_atalk.cgi', method => 'GET', params => {action => 'edit', index => '99'});
    is($rc, 0, 'edit_atalk.cgi out-of-range index exits cleanly');
    like($out, qr/Parameter error/, 'edit_atalk.cgi rejects out-of-range index');

    ($rc, $out) = run_cgi('edit_vol_section.cgi', method => 'GET', params => {action => 'edit_volume', index => '2'});
    is($rc, 0, 'edit_vol_section.cgi exits cleanly');
    unlike($out, qr/onclick='alert\(1\)'/, 'edit_vol_section.cgi escapes attribute breakout in vol size limit');
    like($out, qr/100&#39; onclick=&#39;alert\(1\)/, 'vol size limit value is HTML-escaped');
}

done_testing();

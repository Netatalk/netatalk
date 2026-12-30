#!/usr/bin/env perl

# Generates compilation instructions from GitHub workflow files
# meant to be appended to the INSTALL.md file
#
# (c) 2025-2026 Daniel Markstedt <daniel@mindani.net>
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

use strict;
use warnings;
use YAML::PP;
use YAML::PP::Common qw/ PRESERVE_ORDER /;

if (grep { $_ eq '--help' || $_ eq '-h' } @ARGV) {
    print "Usage: $0 input_file [input_file ...] output_file\n";
    print "  input_file   Path to a workflow YAML file (one or more required)\n";
    print "  output_file  Path to the output markdown file (required)\n";
    exit 0;
}

if (@ARGV < 2) {
    print "Usage: $0 input_file [input_file ...] output_file\n";
    print "  input_file   Path to a workflow YAML file (one or more required)\n";
    print "  output_file  Path to the output markdown file (required)\n";
    exit 1;
}

my $output_file = pop @ARGV;
my @input_files = @ARGV;

foreach my $input_file (@input_files) {
    unless (-e $input_file) {
        die "Error: Input file '$input_file' does not exist.\n";
    }
}

my $ypp = YAML::PP->new(preserve => PRESERVE_ORDER);

sub format_shell_command {
    my ($shell) = @_;

    return unless defined $shell;

    $shell =~ s/\\\n\s+//g;
    $shell =~ s/-Dbuildtype=debugoptimized/-Dbuildtype=release/g;
    $shell =~ s/-Dwith-init-hooks=false/-Dwith-init-hooks=true/g;
    $shell =~ s/-Dwith-insecure-uams=true ?//g;
    $shell =~ s/^\s*set\b[^\n]*(?:\n|$)//gm;
    $shell =~ s/^\s*.*-V\s*(?:\n|$)//gm;
    $shell =~ s/^.*\b_netatalk\b.*(?:\n|$)//gm;
    $shell =~ s/\n+$//;

    return $shell;
}

sub merged_environment {
    my (@environments) = @_;
    my %environment;

    foreach my $source (@environments) {
        next unless defined $source;
        @environment{keys %{$source}} = values %{$source};
    }

    return \%environment;
}

sub substitute_environment_variables {
    my ($shell, $environment) = @_;

    return unless defined $shell;

    my %resolved;
    my %resolving;
    my $replacement;
    my $resolve_value;
    $resolve_value = sub {
        my ($name) = @_;

        return $resolved{$name} if exists $resolved{$name};
        return undef unless exists $environment->{$name};
        return undef if $resolving{$name};

        local $resolving{$name} = 1;
        my $value = $environment->{$name};
        $value = '' unless defined $value;
        $value =~ s/\$\{\{\s*env\.([A-Za-z_][A-Za-z0-9_]*)\s*\}\}/
            defined($replacement = $resolve_value->($1)) ? $replacement : $&/gex;
        return $resolved{$name} = $value;
    };

    $shell =~ s/\$\{\{\s*env\.([A-Za-z_][A-Za-z0-9_]*)\s*\}\}/
        defined($replacement = $resolve_value->($1)) ? $replacement : $&/gex;

    return $shell;
}

sub wanted_step {
    my ($step) = @_;

    return unless exists $step->{name};

    my %wanted = map { $_ => 1 } (
                                  'Install dependencies',
                                  'Configure',
                                  'Build',
                                  'Test',
                                  'Install',
                                  'Build on VM',
    );

    return $wanted{$step->{name}};
}

sub format_job_name {
    my ($name) = @_;

    if ($name =~ /-\s*([^(]+?)\s*\(/) {
        return $1;
    }

    return $name;
}

sub render_step {
    my ($markdown, $step, $environment) = @_;

    if (exists $step->{uses} && $step->{uses} =~ /^vmactions\//) {
        push @{$markdown},
          "Install dependencies",
          "",
          "```shell",
          format_shell_command(substitute_environment_variables($step->{with}->{prepare}, $environment)),
          "```",
          "",
          "Build and install",
          "",
          "```shell",
          format_shell_command(substitute_environment_variables($step->{with}->{run}, $environment)),
          "```",
          "";
    } else {
        push @{$markdown},
          $step->{name},
          "",
          "```shell",
          format_shell_command(substitute_environment_variables($step->{run}, $environment)),
          "```",
          "";
    }
}

my @markdown = (
               "",
               "## OS Specific Compilation Examples",
               "",
               "Below are instructions on how to compile Netatalk from source for specific operating systems.",
               "",
               "**Note:** Installation commands may require `sudo` privileges depending on your system configuration.",
               "",
);

foreach my $input_file (@input_files) {
    my $workflow;
    eval { $workflow = $ypp->load_file($input_file); };
    if ($@) {
        die "Error parsing YAML file '$input_file': $@\n";
    }

    my %rendered_jobs;
    foreach my $key (keys %{$workflow->{jobs}}) {
        my $job      = $workflow->{jobs}->{$key};
        my $job_name = format_job_name($job->{name});
        my @steps    = grep { wanted_step($_) } @{$job->{steps}};
        next unless @steps;
        next if $rendered_jobs{$job_name}++;

        push @markdown, "### " . $job_name, "";

        foreach my $step (@steps) {
            my $environment = merged_environment(
                                                 $workflow->{env}, $job->{env}, $step->{env},
            );
            render_step(\@markdown, $step, $environment);
        }
    }
}

my $needs_leading_newline = -s $output_file;
if ($needs_leading_newline) {
    open(my $existing_fh, '<', $output_file)
      or die "Could not open file '$output_file' for reading: $!";
    seek($existing_fh, -1, 2)
      or die "Could not seek in file '$output_file': $!";
    $needs_leading_newline = <$existing_fh> ne "\n";
    close $existing_fh;
}

open(my $fh, '>>', $output_file) or die "Could not open file '$output_file' for appending: $!";
print $fh "\n" if $needs_leading_newline;
print $fh join("\n", @markdown);
close $fh;

print "Appended to $output_file\n";

#!/usr/bin/env perl
use strict;
use warnings;
use FindBin;
use File::Temp qw(tempdir);
use IO::Select;
use IO::Socket::INET;
use POSIX qw(WNOHANG);
use Socket qw(SOL_SOCKET SO_LINGER SO_RCVBUF);
use Time::HiRes qw(sleep time);
use Time::Local qw(timegm);

my $dir = tempdir('aesdsocket-test-XXXXXX', TMPDIR => 1, CLEANUP => 1);
my $probe = IO::Socket::INET->new(LocalAddr => '127.0.0.1', LocalPort => 0,
                                  Listen => 1) or die "Cannot allocate test port: $!\n";
my $port = $probe->sockport;
close $probe;

open my $source, '<', "$FindBin::Bin/aesdsocket.c" or die "Cannot open source: $!\n";
local $/;
my $code = <$source>;
close $source;
$code =~ s/^#define PORT 9000$/#define PORT $port/m or die "Cannot set test port\n";
$code =~ s/^#define PORT_STR "9000"$/#define PORT_STR "$port"/m or die "Cannot set test port string\n";
$code =~ s{^#define FILE_PATH "/var/tmp/aesdsocketdata"$}{#define FILE_PATH "$dir/data"}m
    or die "Cannot set test data path\n";
$code =~ s{^#define LOCK_FILE "/tmp/aesdsocket.lock"$}{#define LOCK_FILE "$dir/lock"}m
    or die "Cannot set test lock path\n";
open my $compiler, '|-', 'gcc', '-Wall', '-Werror', '-g', '-pthread', '-x', 'c',
    '-', '-o', "$dir/aesdsocket" or die "Cannot start compiler: $!\n";
print {$compiler} $code or die "Cannot write to compiler: $!\n";
close $compiler or die "Test server build failed\n";

my $child;
END {
    my $status = $?;
    if ($child) {
        kill 'KILL', $child;
        waitpid($child, 0);
    }
    $? = $status;
}

sub connect_client {
    my $socket = IO::Socket::INET->new(PeerAddr => '127.0.0.1', PeerPort => $port,
                                       Proto => 'tcp');
    $socket->autoflush(1) if $socket;
    return $socket;
}

sub read_until {
    my ($socket, $pattern) = @_;
    my $selector = IO::Select->new($socket);
    my $data = '';
    my $deadline = time + 3;
    while (time < $deadline && $data !~ $pattern) {
        next unless $selector->can_read(0.1);
        my $count = sysread($socket, my $buffer, 4096);
        defined $count && $count > 0 or die "Connection closed before expected response\n";
        $data .= $buffer;
    }
    $data =~ $pattern or die "Timed out waiting for server response\n";
    return $data;
}

sub run_timer_test {
    $child = fork();
    defined $child or die "Cannot fork server: $!\n";
    if ($child == 0) {
        $ENV{TZ} = 'UTC';
        $ENV{LC_ALL} = 'fr_FR.UTF-8';
        exec "$dir/aesdsocket" or die "Cannot start server: $!\n";
    }

    my $client;
    for (1..50) {
        $client = connect_client();
        last if $client;
        if (waitpid($child, WNOHANG) == $child) {
            $child = undef;
            die "Server exited during startup\n";
        }
        sleep 0.1;
    }
    $client or die "Server did not start\n";
    my $start = time;
    print {$client} 'fragment-' or die "Cannot send message fragment: $!\n";

    my @observed;
    my @records;
    my $deadline = $start + 25;
    while (time < $deadline && @observed < 2) {
        if (-e "$dir/data") {
            open my $data_file, '<', "$dir/data" or die "Cannot read data file: $!\n";
            my $data = <$data_file> // '';
            close $data_file;
            my @timestamps = ($data =~ /^(timestamp:[^\n]*\n)/mg);
            while (@observed < @timestamps) {
                push @observed, time;
                push @records, $timestamps[@observed - 1];
                if (@observed == 1) {
                    print {$client} "complete\n" or die "Cannot finish message: $!\n";
                    read_until($client, qr/fragment-complete\n/);
                }
            }
        }
        sleep 0.05 if @observed < 2;
    }
    @observed == 2 or die "Did not observe two timestamps\n";
    $observed[0] - $start >= 8.5 && $observed[0] - $start < 14
        or die "First timestamp was not written after ten seconds\n";
    $observed[1] - $observed[0] >= 8.5 && $observed[1] - $observed[0] < 14
        or die "Timestamps were not written ten seconds apart\n";

    my %months = map { (qw(Jan Feb Mar Apr May Jun Jul Aug Sep Oct Nov Dec))[$_] => $_ } 0..11;
    for my $i (0..1) {
        $records[$i] =~ /^timestamp:(?:Mon|Tue|Wed|Thu|Fri|Sat|Sun), (\d{2}) (Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec) (\d{4}) (\d{2}):(\d{2}):(\d{2}) \+0000\n\z/
            or die "Invalid RFC 2822 timestamp: $records[$i]";
        my $timestamp = timegm($6, $5, $4, $1, $months{$2}, $3);
        abs($timestamp - $observed[$i]) < 3 or die "Timestamp does not match wall-clock time\n";
    }
    open my $data_file, '<', "$dir/data" or die "Cannot read data file: $!\n";
    my $data = <$data_file> // '';
    close $data_file;
    $data =~ /^fragment-complete\n/m or die "Message was intermixed with a timestamp\n";

    close $client;
    kill 'TERM', $child or die "Cannot signal server: $!\n";
    my $exit_deadline = time + 3;
    while (time < $exit_deadline) {
        if (waitpid($child, WNOHANG) == $child) {
            my $status = $?;
            $child = undef;
            $status == 0 or die "Timer test server exited with status $status\n";
            print "PASS: timestamp format, interval, and message isolation\n";
            return;
        }
        sleep 0.05;
    }
    die "Timer test server did not exit\n";
}

sub run_test {
    my ($signal) = @_;
    $child = fork();
    defined $child or die "Cannot fork server: $!\n";
    if ($child == 0) {
        exec "$dir/aesdsocket" or die "Cannot start server: $!\n";
    }

    my $a;
    for (1..50) {
        $a = connect_client();
        last if $a;
        if (waitpid($child, WNOHANG) == $child) {
            $child = undef;
            die "Server exited during startup\n";
        }
        sleep 0.1;
    }
    $a or die "Server did not start\n";
    my $b = connect_client() or die "Cannot connect second client: $!\n";
    print {$a} 'AAA-' or die "Cannot send first fragment: $!\n";
    sleep 0.2;
    print {$b} "BBB-end\n" or die "Cannot send second message: $!\n";
    my $b_response = read_until($b, qr/BBB-end\n/);
    $b_response !~ /AAA-/ or die "Incomplete message was intermixed\n";
    print {$a} "end\n" or die "Cannot send final fragment: $!\n";
    my $a_response = read_until($a, qr/AAA-end\n/);
    $a_response =~ /^BBB-end\n/m && $a_response =~ /^AAA-end\n/m
        or die "Concurrent messages were intermixed or lost\n";
    close $a;
    close $b;

    my $partial = connect_client() or die "Cannot connect partial client: $!\n";
    print {$partial} 'discarded-fragment' or die "Cannot send partial message: $!\n";
    shutdown($partial, 1) or die "Cannot shut down partial client: $!\n";
    IO::Select->new($partial)->can_read(3) or die "Partial client was not closed\n";
    my $partial_count = sysread($partial, my $partial_response, 1);
    defined $partial_count && $partial_count == 0 or die "Unexpected partial response\n";
    close $partial;
    my $check = connect_client() or die "Cannot connect verification client: $!\n";
    print {$check} "complete-message\n" or die "Cannot send verification message: $!\n";
    my $check_response = read_until($check, qr/complete-message\n/);
    $check_response !~ /discarded-fragment/ or die "Incomplete message was stored\n";
    close $check;

    my $reset = connect_client() or die "Cannot connect reset client: $!\n";
    setsockopt($reset, SOL_SOCKET, SO_LINGER, pack('ii', 1, 0))
        or die "Cannot configure reset: $!\n";
    print {$reset} "reset-client\n" or die "Cannot send reset message: $!\n";
    close $reset;

    for (1..25) {
        my $client = connect_client() or die "Cannot connect short-lived client: $!\n";
        close $client;
    }

    my $slow;
    if ($signal eq 'TERM') {
        $slow = connect_client() or die "Cannot connect slow client: $!\n";
        setsockopt($slow, SOL_SOCKET, SO_RCVBUF, pack('i', 4096))
            or die "Cannot set receive buffer: $!\n";
        my $message = ('S' x (8 * 1024 * 1024)) . "\n";
        print {$slow} $message or die "Cannot send long message: $!\n";
        my $deadline = time + 10;
        while (time < $deadline && (!-e "$dir/data" || -s "$dir/data" < length($message))) {
            sleep 0.05;
        }
        -e "$dir/data" && -s "$dir/data" >= length($message)
            or die "Long message was not written\n";
    }

    my $idle = connect_client() or die "Cannot connect idle client: $!\n";
    print {$idle} 'unfinished' or die "Cannot send idle fragment: $!\n";
    sleep 0.2;
    kill $signal, $child or die "Cannot signal server: $!\n";
    my $deadline = time + 3;
    my $exited = 0;
    while (time < $deadline) {
        if (waitpid($child, WNOHANG) == $child) {
            my $status = $?;
            $child = undef;
            $status == 0 or die "Server exited with status $status after SIG$signal\n";
            $exited = 1;
            last;
        }
        sleep 0.05;
    }
    $exited or die "Server did not exit after SIG$signal\n";
    IO::Select->new($idle)->can_read(1) or die "Idle client was not closed\n";
    my $count = sysread($idle, my $buffer, 1);
    defined $count && $count == 0 or die "Idle client was not closed cleanly\n";
    close $idle;
    close $slow if $slow;
    !-e "$dir/data" or die "Data file was not removed on shutdown\n";
    print "PASS: concurrent clients and SIG$signal shutdown\n";
}

run_timer_test();
run_test('TERM');
run_test('INT');

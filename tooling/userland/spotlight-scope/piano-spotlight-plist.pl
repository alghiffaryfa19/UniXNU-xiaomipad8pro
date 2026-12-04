#!/usr/bin/perl
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Called by live-apply-item.sh. Only "edit" writes, always to a staged copy.
use strict;
use warnings;
use Encode qw(encode);
use XML::Parser;

my ($volume_uuid, $op, $role, $file, $reference) = @ARGV;
my %wanted = (
    boot => [qw(/Users /Applications /private/var /Volumes /System/Volumes/Data /private/var/ngpu /private/var/piano)],
    data => [qw(/private/var /.Spotlight-V100 /.fseventsd)],
);
my $uuid = qr/[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}/i;
die "invalid store role\n" unless exists $wanted{$role};

# Retain the wire offsets of each element. An XML write can then splice just
# the array, including in a plist with comments or noncanonical whitespace.
sub parse_xml {
    my ($xml) = @_;
    my (@stack, $doc);
    XML::Parser->new(Handlers => {
        Entity => sub { die "custom XML entity\n" },
        ExternEnt => sub { die "external XML entity\n" },
        Start => sub {
            my ($p, $tag, %attrs) = @_;
            if ($tag eq 'plist') {
                die "expected plist version 1.0\n" unless ($attrs{version} // '') eq '1.0';
                delete $attrs{version};
            }
            die "unexpected attribute on $tag\n" if keys %attrs;
            push @stack, { type => $tag, text => '', children => [],
                           open_end => $p->current_byte + length($p->original_string) };
        },
        Char => sub { $stack[-1]{text} .= $_[1] },
        End => sub {
            my ($p, $tag) = @_;
            my $n = pop @stack;
            my $children = delete $n->{children};
            $n->{end} = $p->current_byte;
            $n->{after} = $n->{end} + length($p->original_string);
            die "text outside a plist value\n" if $tag =~ /^(dict|array|plist)$/ && $n->{text} =~ /\S/;
            if ($tag eq 'dict') {
                my %fields;
                while (@$children) {
                    my ($key, $value) = splice @$children, 0, 2;
                    die "invalid or duplicate dictionary key\n"
                        unless $key->{type} eq 'key' && $value && !exists $fields{$key->{text}};
                    $fields{$key->{text}} = $value;
                }
                $n->{fields} = \%fields;
            } elsif ($tag eq 'array' || $tag eq 'plist') {
                $n->{items} = $children;
            } elsif (@$children) {
                die "unexpected children of $tag\n";
            }
            if (@stack) { push @{$stack[-1]{children}}, $n } else { $doc = $n }
        },
    })->parse($xml);
    die "expected one plist dictionary\n" unless $doc->{type} eq 'plist' && @{$doc->{items}} == 1;
    return $doc->{items}[0];
}

# Check keys and plist types, allowing new UUIDs, dates, flags and build IDs.
sub fields {
    my ($node, %schema) = @_;
    die "expected dictionary\n" unless $node->{type} eq 'dict';
    my $f = $node->{fields};
    die "unexpected dictionary keys\n" unless keys(%$f) == keys(%schema);
    for my $key (keys %schema) {
        die "expected $key ($schema{$key})\n" unless exists $f->{$key} && $f->{$key}{type} eq $schema{$key};
    }
    return $f;
}

sub load_store {
    my ($path) = @_;
    open my $in, '<:raw', $path or die "$path: $!";
    local $/;
    my $bytes = <$in>;
    close $in or die "$path: $!";
    my $binary = substr($bytes, 0, 8) eq 'bplist00';
    my $xml = $bytes;
    if ($binary) {
        open my $convert, '-|', '/usr/bin/plutil', '-convert', 'xml1', '-o', '-', $path or die "$path: $!";
        $xml = <$convert>;
        close $convert or die "invalid binary plist: $path\n";
    } else {
        system('/usr/bin/plutil', '-lint', '-s', $path) == 0 or die "invalid plist: $path\n";
    }
    my $root = fields(parse_xml($xml),
        Annotations => 'dict', Exclusions => 'array', Options => 'dict', Stores => 'dict',
        ConfigurationCreationDate => 'date', ConfigurationCreationVersion => 'string',
        ConfigurationModificationDate => 'date', ConfigurationModificationVersion => 'string',
        ConfigurationVolumeUUID => 'string', ConfigurationWriteback => 'false');
    my $id = $root->{ConfigurationVolumeUUID}{text};
    die "unexpected $role volume UUID in $path\n" unless $id =~ /^$uuid\z/ &&
        ($role eq 'boot' ? uc($id) eq $volume_uuid : uc($id) ne $volume_uuid);
    my $options = fields($root->{Options}, ConfigurationType => 'string');
    die "unexpected configuration type in $path\n" unless $options->{ConfigurationType}{text} eq 'Default';
    my $stores = $root->{Stores}{fields};
    my ($store_id) = keys %$stores;
    die "expected one UUID-keyed store in $path\n" unless keys(%$stores) == 1 && $store_id =~ /^$uuid\z/;
    my $store = fields($stores->{$store_id}, CreationDate => 'date', CreationVersion => 'string',
        CreationVolumeFlags => 'integer', IndexVersion => 'integer', PartialPath => 'string',
        PolicyDate => 'date', PolicyLevel => 'string', PolicyProcess => 'string',
        PolicyVersion => 'string', UpdateVolumeFlags => 'integer');
    die "unexpected store path or policy in $path\n" unless $store->{PartialPath}{text} eq '/' &&
        $store->{PolicyLevel}{text} eq 'kMDConfigSearchLevelReadWrite';

    my $annotations = fields($root->{Annotations}, Creation_Predicates => 'dict', DebugKey1 => 'string',
        DefaultStore_EffectiveSearch => 'integer', DefaultStore_RequestedSearch => 'integer');
    my $location = 'policy.location.' . ($role eq 'boot' ? 'copied' : 'volume');
    my @predicates = (qw(false fstype.apfs has.uuid interconnect.ufs self.appleinternal self.server
        status.neverindex supports.catsearch supports.fileids supports.volfs true), $location, 'uuid.' . lc($id),
        map { "is.$_" } qw(ROSP alreadyindexed apfssnapshot automount backupstore backupvolume bootablevolume
        cameramedia diskimage dontbrowse ejectable enterprise external externalvolumes.defaultoff
        externalvolumes.ignore filevault forcedefaultindex forcefsonly home internal ipod iseffectiverootfs
        local lowdiskspace network noowners pairedIndex pairedTarget preboot quarantined readonly removable
        rootfs safeboot syntheticmount tinyvolume windowsbootablevolume xsan));
    my $pred = fields($annotations->{Creation_Predicates}, map { $_ => 'integer' } @predicates);
    for my $key ('fstype.apfs', 'has.uuid', $location, 'uuid.' . lc($id)) {
        die "unexpected $key in $path\n" unless $pred->{$key}{text} eq '1';
    }
    for my $key (qw(is.bootablevolume is.iseffectiverootfs is.readonly is.rootfs)) {
        die "unexpected $key in $path\n" unless $pred->{$key}{text} eq ($role eq 'boot' ? '1' : '0');
    }

    my $array = $root->{Exclusions};
    my %seen;
    for my $item (@{$array->{items}}) {
        die "expected unique absolute paths in $path\n" unless $item->{type} eq 'string' &&
            $item->{text} =~ m{\A/} && !$seen{$item->{text}}++;
    }
    return ($bytes, $binary, $array, \%seen);
}

sub xml_append {
    my ($bytes, $array, @paths) = @_;
    # All inserted characters are ASCII. Match the tag width in UTF-16 XML.
    my $encoding = $bytes =~ /\A(?:\xff\xfe|<\0)/ ? 'UTF-16LE'
                 : $bytes =~ /\A(?:\xfe\xff|\0<)/ ? 'UTF-16BE' : 'ASCII';
    my $items = encode($encoding, join('', map { "\n\t\t<string>$_</string>" } @paths));
    my $end = $array->{end};
    if ($end == $array->{after}) {  # Expat reports a zero-length end event for <array/>.
        my $tail = encode($encoding, '/>');
        die "unrecognized empty array in $file\n" unless substr($bytes, $end - length($tail), length($tail)) eq $tail;
        substr($bytes, $end - length($tail), length($tail),
               encode($encoding, '>') . $items . encode($encoding, "\n\t</array>"));
    } else {
        my $at = @{$array->{items}} ? $array->{items}[-1]{after} : $array->{open_end};
        $items .= encode($encoding, "\n\t") if $at == $end;
        substr($bytes, $at, 0, $items);
    }
    return $bytes;
}

# In bplist00, values are referenced by object number. Keep the existing
# object area verbatim and redirect just the array's offset to its extended
# record. If the reference width grows, only container references need widening.
sub uint { return unpack('Q>', "\0" x (8 - length($_[0])) . $_[0]) }
sub packed { return substr(pack('Q>', $_[0]), -$_[1]) }
sub width {
    my ($value) = @_;
    for my $size (1, 2, 4) { return $size if $value < 2 ** (8 * $size) }
    return 8;
}
sub sized_tag {
    my ($tag, $count) = @_;
    return chr($tag + $count) if $count < 15;
    my $size = width($count);
    my %int_tag = (1 => 0x10, 2 => 0x11, 4 => 0x12, 8 => 0x13);
    return chr($tag + 15) . chr($int_tag{$size}) . packed($count, $size);
}
sub binary_append {
    my ($bytes, @missing) = @_;
    my ($off_size, $ref_size, $count, $root, $table) = unpack('x6 C C Q> Q> Q>', substr($bytes, -32));
    my @offsets = map { uint(substr($bytes, $table + $_ * $off_size, $off_size)) } 0 .. $count - 1;
    # Apple's reader requires the object count itself to fit this width.
    my $new_ref = width($count + @missing);
    $new_ref = $ref_size if $ref_size > $new_ref;
    my $out = substr($bytes, 0, $table);
    my $array_id;
    # The validated tree has exactly one array, a direct value of the root.
    for my $id ($root, grep { $_ != $root } 0 .. $count - 1) {
        next if defined($array_id) && $id != $array_id && $new_ref == $ref_size;
        my $pos = $offsets[$id];
        my $tag = ord(substr($bytes, $pos++, 1));
        my ($type, $n) = ($tag >> 4, $tag & 15);
        next unless $type == 0xd || $type == 0xa;
        if ($n == 15) {
            my $int = ord(substr($bytes, $pos++, 1));
            die "invalid container length\n" unless $int >= 0x10 && $int <= 0x13;
            my $size = 1 << ($int - 0x10);
            $n = uint(substr($bytes, $pos, $size));
            $pos += $size;
        }
        my $slots = $type == 0xd ? 2 * $n : $n;
        die "invalid binary reference table\n" if $slots > ($table - $pos) / $ref_size;
        my @refs = map { uint(substr($bytes, $pos + $_ * $ref_size, $ref_size)) } 0 .. $slots - 1;
        die "invalid binary object reference\n" if grep { $_ >= $count } @refs;
        if ($id == $root) {
            my @arrays = grep { ord(substr($bytes, $offsets[$_], 1)) >> 4 == 0xa } @refs[$n .. $#refs];
            die "expected one binary Exclusions array\n" unless @arrays == 1;
            $array_id = $arrays[0];
        }
        if ($id == $array_id) {
            for my $path (@missing) {
                push @refs, scalar @offsets;
                push @offsets, length($out);
                $out .= sized_tag(0x50, length($path)) . $path;  # fixed ASCII paths
            }
            $n = @refs;
        } elsif ($new_ref == $ref_size) {
            next;
        }
        $offsets[$id] = length($out);
        $out .= sized_tag($type << 4, $n) . join('', map { packed($_, $new_ref) } @refs);
    }
    my $new_table = length($out);
    my $new_off = width($new_table);
    return $out . join('', map { packed($_, $new_off) } @offsets) .
        pack('x6 C C Q> Q> Q>', $new_off, $new_ref, scalar @offsets, $root, $new_table);
}

my ($bytes, $binary, $array, $seen) = load_store($file);
my @missing = grep { !exists $seen->{$_} } @{$wanted{$role}};
if ($op eq 'retained') {
    my (undef, undef, undef, $expected) = load_store($reference);
    die "mds dropped exclusions in $file\n" if @missing || grep { !exists $seen->{$_} } keys %$expected;
} elsif ($op eq 'restorable') {
    my (undef, undef, undef, $prior) = load_store($reference);
    my %allowed = map { $_ => 1 } (keys %$prior, @{$wanted{$role}});
    die "unrelated exclusions changed in $file\n" if
        (grep { !exists $seen->{$_} } keys %$prior) || (grep { !exists $allowed{$_} } keys %$seen);
} elsif ($op eq 'edit') {
    exit 0 unless @missing;
    $bytes = $binary ? binary_append($bytes, @missing) : xml_append($bytes, $array, @missing);
    open my $out, '>:raw', $file or die "$file: $!";
    print {$out} $bytes or die "$file: $!";
    close $out or die "$file: $!";
    my (undef, undef, $edited) = load_store($file);
    my @expected = ((map { $_->{text} } @{$array->{items}}), @missing);
    my @actual = map { $_->{text} } @{$edited->{items}};
    die "edit verification failed: $file\n" unless @actual == @expected &&
        !grep { $actual[$_] ne $expected[$_] } 0 .. $#actual;
} else {
    die "invalid operation\n" unless $op eq 'check';
}

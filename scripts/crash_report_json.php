#!/usr/bin/env php
<?php
// The parts of generate_crash_report that read or write JSON, and the zip where
// there is no zip program.  PHP, as every platform FPP runs on has it: Windows
// and macOS come without a usable python3.
//
//   secret-keys <settings.json>             keys to redact, as an ERE alternation
//   interface-fields <interface-settings.json>   fields that may leave the device
//   contact <settings.json> <settings> <purpose> <out>   contact.json
//   fpp-info <in> <out>                     without what names the host
//   zip <directory> <out.zip>
//
// Exits non-zero, writing nothing, when it can't: the caller then leaves the
// file out or falls back to redacting more.

if (PHP_SAPI !== 'cli') {
    exit(1);
}
ini_set('display_errors', 'stderr');

function readJson($file)
{
    $data = json_decode((string) @file_get_contents($file), true);
    if (!is_array($data)) {
        exit(1);
    }
    return $data;
}

function writeOrRemove($file, $text)
{
    if ($text === false || @file_put_contents($file, $text) !== strlen($text)) {
        @unlink($file);
        exit(1);
    }
}

function isIdentifier($s)
{
    return preg_match('/^[A-Za-z_][A-Za-z0-9_]*$/D', $s) === 1;
}

$a = array_slice($argv, 2);
switch ($argv[1] ?? '') {
    case 'secret-keys':
        $names = array();
        foreach (readJson($a[0])['settings'] ?? array() as $k => $v) {
            if (is_array($v) && (($v['type'] ?? '') === 'password' || !empty($v['pii'])) && isIdentifier((string) $k)) {
                $names[] = (string) $k;
            }
        }
        // Longest first so an ERE alternation prefers the most specific match.
        usort($names, function ($x, $y) {
            return strlen($y) - strlen($x) ?: strcmp($x, $y);
        });
        echo implode('|', $names), "\n";
        break;

    case 'interface-fields':
        $names = array();
        foreach (readJson($a[0])['fields'] ?? array() as $k => $v) {
            if (is_array($v) && !empty($v['gatherStats']) && isIdentifier((string) $k)) {
                $names[] = (string) $k;
            }
        }
        sort($names, SORT_STRING);
        echo implode('|', $names), "\n";
        break;

    case 'contact':
        list($meta, $settings, $purpose, $out) = $a;
        $found = array();
        $info = readJson($meta)['settings'] ?? array();
        foreach (@file($settings, FILE_IGNORE_NEW_LINES) ?: array() as $line) {
            if (preg_match('/^\s*([A-Za-z0-9_]+)\s*=\s*(.*)/', $line, $m) &&
                ($info[$m[1]]['piiPurpose'] ?? null) === $purpose) {
                $found[$m[1]] = trim(trim($m[2]), "\"'");
            }
        }
        $found = array_filter($found, 'strlen');
        if ($found) {
            $found['_purpose'] = $purpose;
            writeOrRemove($out, json_encode($found, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES | JSON_INVALID_UTF8_SUBSTITUTE));
        }
        break;

    case 'fpp-info':
        $info = readJson($a[0]);
        unset($info['addresses'], $info['hostname'], $info['HostDescription']);
        writeOrRemove($a[1], json_encode($info ?: new stdClass(), JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES | JSON_INVALID_UTF8_SUBSTITUTE));
        break;

    case 'zip':
        if (!class_exists('ZipArchive')) {
            exit(1);
        }
        $dir = rtrim(str_replace('\\', '/', $a[0]), '/');
        $zip = new ZipArchive();
        if ($zip->open($a[1], ZipArchive::CREATE | ZipArchive::OVERWRITE) !== true) {
            exit(1);
        }
        $files = new RecursiveIteratorIterator(new RecursiveDirectoryIterator($dir, FilesystemIterator::SKIP_DOTS));
        foreach ($files as $f) {
            $path = str_replace('\\', '/', $f->getPathname());
            if ($f->isFile() && !$zip->addFile($path, substr($path, strlen($dir) + 1))) {
                exit(1);
            }
        }
        exit($zip->close() ? 0 : 1);

    default:
        fwrite(STDERR, "usage: see the top of this file\n");
        exit(1);
}

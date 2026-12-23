<?php
/**
 * PHP on Windows, for code written for a POSIX system.
 *
 * FPP's pages run a few hundred shell commands.  PHP on Windows gives them to
 * cmd.exe, and its escapeshellarg() quotes for cmd.exe, so none would work.
 * The front door (src/frontdoor/Desktop.cpp) lists the functions defined here
 * in php.ini's disable_functions, which lets a script define them itself, and
 * has every script start with this file.  The commands then run in the busybox
 * shell FPP ships, quoted for it.
 *
 * proc_open() stays PHP's own.  Given an array it needs no shell; for a command
 * line, pass it ShellCommand($cmd).  Its null device is NULL_DEVICE.  Both are
 * in common.php, for every platform.
 *
 * realpath() and tempnam() give "/" in place of "\", which PHP and Windows take
 * just as well: a path is compared with, or built from, others written with "/",
 * and "\" is lost in a shell command.
 */

// Only the front door's php.ini loads this file, and only on Windows: elsewhere
// PHP's own functions are enabled, and these could not be declared.

// A script that sets PATH with putenv() leaves php-cgi without one: PHP on
// Windows removes the variable when the request ends, in place of restoring it,
// and the next request in that process would find no program and no DLL.
if (getenv('FPP_DESKTOP_PATH') && getenv('PATH', true) !== getenv('FPP_DESKTOP_PATH')) {
    putenv('PATH=' . getenv('FPP_DESKTOP_PATH'));
}

/**
 * The argument list that runs $command in the busybox shell.  The command goes
 * in the environment, since the shell's own arguments pass through Windows'
 * quoting and busybox's wildcard expansion.  busybox turns each "\" of a
 * variable it is given into "/", so they are sent as \x01.
 */
function FPPWindowsShellCommand($command)
{
    putenv('FPP_SHELL_COMMAND=' . strtr($command, array("\x01" => '', '\\' => "\x01")));
    return array(
        getenv('FPP_BUSYBOX') ?: 'busybox.exe', 'sh', '-c',
        "FPP_C=\${FPP_SHELL_COMMAND//\x01/\\\\}; unset FPP_SHELL_COMMAND; eval \"\$FPP_C\"",
    );
}

/** Starts $command, its output a pipe in $pipes[1]. */
function FPPWindowsRun($command, &$pipes)
{
    if (trim($command) === '') {
        throw new ValueError('Argument #1 ($command) cannot be empty');
    }
    $spec = array(0 => array('file', 'NUL', 'r'), 1 => array('pipe', 'w'));
    return @proc_open(FPPWindowsShellCommand($command), $spec, $pipes);
}

function escapeshellarg($arg)
{
    if (strpos($arg, "\0") !== false) {
        throw new ValueError('escapeshellarg(): Argument #1 ($arg) must not contain any null bytes');
    }
    return "'" . str_replace("'", "'\\''", $arg) . "'";
}

function escapeshellcmd($command)
{
    if (strpos($command, "\0") !== false) {
        throw new ValueError('escapeshellcmd(): Argument #1 ($command) must not contain any null bytes');
    }
    $out = '';
    $quote = '';
    $len = strlen($command);
    for ($i = 0; $i < $len; $i++) {
        $c = $command[$i];
        if ($c === "'" || $c === '"') {
            // Quotes are left alone in pairs.
            if ($quote === '' && strpos($command, $c, $i + 1) !== false) {
                $quote = $c;
            } else if ($quote === $c) {
                $quote = '';
            } else {
                $out .= '\\';
            }
        } else if (strpos("#&;`|*?~<>^()[]{}$\\\n\xFF", $c) !== false) {
            $out .= '\\';
        }
        $out .= $c;
    }
    return $out;
}

function shell_exec($command)
{
    $proc = FPPWindowsRun($command, $pipes);
    if (!is_resource($proc)) {
        return false;
    }
    $out = stream_get_contents($pipes[1]);
    fclose($pipes[1]);
    proc_close($proc);
    return $out === '' || $out === false ? null : $out;
}

function exec($command, &$output = null, &$result_code = null)
{
    $proc = FPPWindowsRun($command, $pipes);
    if (!is_resource($proc)) {
        return false;
    }
    if (!is_array($output)) {
        $output = array();
    }
    $last = '';
    while (($line = fgets($pipes[1])) !== false) {
        $last = rtrim($line);
        $output[] = $last;
    }
    fclose($pipes[1]);
    $result_code = proc_close($proc);
    return $last;
}

function system($command, &$result_code = null)
{
    $proc = FPPWindowsRun($command, $pipes);
    if (!is_resource($proc)) {
        return false;
    }
    $last = '';
    while (($line = fgets($pipes[1])) !== false) {
        echo $line;
        if (ob_get_level() === 0) {
            flush(); // as PHP's own does
        }
        $last = rtrim($line);
    }
    fclose($pipes[1]);
    $result_code = proc_close($proc);
    return $last;
}

function passthru($command, &$result_code = null)
{
    $proc = FPPWindowsRun($command, $pipes);
    if (!is_resource($proc)) {
        return false;
    }
    fpassthru($pipes[1]);
    fclose($pipes[1]);
    $result_code = proc_close($proc);
    return null;
}

/** The process each popen() stream belongs to, by the stream's number. */
$GLOBALS['fppWindowsPopen'] = array();

function popen($command, $mode)
{
    $read = $mode[0] === 'r';
    $spec = $read ? array(0 => array('file', 'NUL', 'r'), 1 => array('pipe', 'w')) : array(0 => array('pipe', 'r'));
    $proc = @proc_open(FPPWindowsShellCommand($command), $spec, $pipes);
    if (!is_resource($proc)) {
        return false;
    }
    $stream = $pipes[$read ? 1 : 0];
    $GLOBALS['fppWindowsPopen'][(int) $stream] = $proc;
    return $stream;
}

function pclose($handle)
{
    $id = (int) $handle;
    fclose($handle);
    if (!isset($GLOBALS['fppWindowsPopen'][$id])) {
        return -1;
    }
    $rc = proc_close($GLOBALS['fppWindowsPopen'][$id]);
    unset($GLOBALS['fppWindowsPopen'][$id]);
    return $rc;
}

function realpath($path)
{
    // PHP's own can't be called here.  This finds the same path: its "\\?\"
    // prefix aside, SplFileInfo resolves as realpath() does.
    if (strpos($path, "\0") !== false) {
        return false;
    }
    $real = (new SplFileInfo($path === '' ? '.' : $path))->getRealPath();
    return $real === false ? false : str_replace('\\', '/', $real);
}

function tempnam($directory, $prefix)
{
    $dir = is_dir($directory) ? $directory : sys_get_temp_dir();
    $prefix = preg_replace('/[^A-Za-z0-9._-]/', '_', basename($prefix));
    for ($i = 0; $i < 100; $i++) {
        $file = str_replace('\\', '/', rtrim($dir, '/\\')) . '/' . $prefix . bin2hex(random_bytes(6)) . '.tmp';
        $f = @fopen($file, 'x');
        if ($f !== false) {
            fclose($f);
            return $file;
        }
    }
    return false;
}

/////////////////////////////////////////////////////////////////////////////
// Files

// Windows' locks are mandatory: PHP's own flock() stops every other handle, this
// script's included, from reading or writing the file.  FPP locks a file and
// then has other functions open it, as POSIX allows.  So the lock is one byte
// far past the end of any file, the same one fppd takes (fpp_flock() in
// src/win32/WinPosix.cpp), on a handle of its own.

/** The locks held: by the stream's number, array(stream, handle). */
$GLOBALS['fppWindowsLocks'] = array();

function FPPWindowsUnlock($id)
{
    if (isset($GLOBALS['fppWindowsLocks'][$id])) {
        // Closing the handle releases the lock.
        FPPWindowsKernel()->CloseHandle($GLOBALS['fppWindowsLocks'][$id][1]);
        unset($GLOBALS['fppWindowsLocks'][$id]);
    }
}

/** Opens a file for locking or renaming: a HANDLE, or null. */
function FPPWindowsOpen($path, $access)
{
    $k = FPPWindowsKernel();
    if ($k === null) {
        return null;
    }
    $wide = FPPWindowsWide($path);
    // Shared for reading, writing and deleting; an existing file or folder.
    $h = $k->CreateFileW($wide, $access, 7, null, 3, 0x02000000, 0);
    return $h === -1 ? null : $h;
}

function FPPWindowsWide($s)
{
    $u = iconv('UTF-8', 'UTF-16LE', $s);
    $w = FPPWindowsKernel()->new('uint16_t[' . (intdiv(strlen($u), 2) + 1) . ']');
    FFI::memcpy($w, $u, strlen($u));
    return $w;
}

function flock($stream, $operation, &$would_block = null)
{
    $would_block = 0;
    // A stream closed since then has let go of its lock.
    foreach ($GLOBALS['fppWindowsLocks'] as $held => $lock) {
        if (!is_resource($lock[0])) {
            FPPWindowsUnlock($held);
        }
    }
    $id = (int) $stream;
    if (($operation & 3) === LOCK_UN) {
        fflush($stream);
        FPPWindowsUnlock($id);
        return true;
    }
    FPPWindowsUnlock($id);
    $path = realpath(stream_get_meta_data($stream)['uri'] ?? '');
    $h = $path === false ? null : FPPWindowsOpen($path, 0x80000000);
    if ($h === null) {
        return false;
    }
    $k = FPPWindowsKernel();
    $at = $k->new('OVERLAPPED');
    $at->OffsetHigh = 0x40000000;
    $flags = (($operation & 3) === LOCK_EX ? 2 : 0) | ($operation & LOCK_NB ? 1 : 0);
    if (!$k->LockFileEx($h, $flags, 0, 1, 0, FFI::addr($at))) {
        $k->CloseHandle($h);
        $would_block = 1;
        return false;
    }
    if (count($GLOBALS['fppWindowsLocks']) === 0) {
        // php-cgi goes on to the next request; the locks must not.
        register_shutdown_function(function () {
            foreach (array_keys($GLOBALS['fppWindowsLocks']) as $id) {
                FPPWindowsUnlock($id);
            }
        });
    }
    $GLOBALS['fppWindowsLocks'][$id] = array($stream, $h);
    return true;
}

function file_put_contents($filename, $data, $flags = 0, $context = null)
{
    $append = ($flags & FILE_APPEND) !== 0;
    $lock = ($flags & LOCK_EX) !== 0;
    $useInclude = ($flags & FILE_USE_INCLUDE_PATH) !== 0;
    $mode = $append ? 'ab' : ($lock ? 'cb' : 'wb');
    $f = $context === null ? fopen($filename, $mode, $useInclude) : fopen($filename, $mode, $useInclude, $context);
    if ($f === false) {
        return false;
    }
    if ($lock) {
        if (!flock($f, LOCK_EX)) {
            fclose($f);
            return false;
        }
        if (!$append) {
            ftruncate($f, 0);
        }
    }
    if (is_resource($data)) {
        $n = stream_copy_to_stream($data, $f);
    } else {
        $data = is_array($data) ? implode('', $data) : (string) $data;
        $n = $data === '' ? 0 : fwrite($f, $data);
        if ($n !== strlen($data)) {
            $n = false;
        }
    }
    if ($lock) {
        flock($f, LOCK_UN);
    }
    return fclose($f) ? $n : false;
}

/**
 * rename(), also over a file that is open: PHP's own fails then, and FPP writes
 * its configuration beside the file and renames it over, with fppd or another
 * page possibly reading it.  fpp_rename() in src/win32/WinPosix.cpp, for PHP.
 */
function rename($from, $to, $context = null)
{
    if (preg_match('#^[a-z][a-z0-9+.-]+://#i', $from . "\n" . $to)) {
        return false; // only files, and FPP renames nothing else
    }
    $target = $to;
    if (!preg_match('#^[A-Za-z]:[/\\\\]#', $target)) {
        $target = getcwd() . '/' . $target;
    }
    $h = FPPWindowsOpen($from, 0x00110000); // DELETE | SYNCHRONIZE
    if ($h === null) {
        trigger_error("rename($from,$to): No such file or directory", E_USER_WARNING);
        return false;
    }
    $k = FPPWindowsKernel();
    $name = iconv('UTF-8', 'UTF-16LE', '\\??\\' . str_replace('/', '\\', $target));
    // FILE_RENAME_INFO: flags (replace, POSIX semantics), root folder, length, name.
    $info = pack('VVPV', 3, 0, 0, strlen($name)) . $name . "\0\0\0\0";
    $buf = $k->new('char[' . strlen($info) . ']');
    FFI::memcpy($buf, $info, strlen($info));
    $ok = $k->SetFileInformationByHandle($h, 22, $buf, strlen($info));
    $k->CloseHandle($h);
    if (!$ok) {
        // Another drive, or not NTFS: a copy, as rename() makes itself.
        $ok = $k->MoveFileExW(FPPWindowsWide($from), FPPWindowsWide($target), 3);
    }
    if (!$ok) {
        trigger_error("rename($from,$to): Permission denied", E_USER_WARNING);
        return false;
    }
    clearstatcache();
    return true;
}

// There are no users to look up: what these are for (giving files to the fpp
// user) has no meaning here.
if (!function_exists('posix_getpwnam')) {
    function posix_getpwnam($name)
    {
        return false;
    }
}

/////////////////////////////////////////////////////////////////////////////
// What common.php reads from /proc elsewhere

/** The Windows functions used below, or null without PHP's FFI. */
function FPPWindowsKernel()
{
    static $kernel = false;
    if ($kernel === false) {
        try {
            $kernel = FFI::cdef('
                typedef struct { uint32_t length, load; uint64_t totalPhys, availPhys, totalPage, availPage, totalVirtual, availVirtual, availExtended; } MEMORYSTATUSEX;
                int GlobalMemoryStatusEx(MEMORYSTATUSEX* status);
                int GetSystemTimes(uint64_t* idle, uint64_t* kernel, uint64_t* user);
                uint64_t GetTickCount64(void);
                typedef struct { uint64_t Internal, InternalHigh; uint32_t Offset, OffsetHigh; void* hEvent; } OVERLAPPED;
                intptr_t CreateFileW(const uint16_t* name, uint32_t access, uint32_t share, void* security, uint32_t disposition, uint32_t flags, intptr_t template_);
                int CloseHandle(intptr_t h);
                int LockFileEx(intptr_t h, uint32_t flags, uint32_t reserved, uint32_t low, uint32_t high, OVERLAPPED* at);
                int SetFileInformationByHandle(intptr_t h, int infoClass, void* info, uint32_t size);
                int MoveFileExW(const uint16_t* from, const uint16_t* to, uint32_t flags);
            ', 'kernel32.dll');
        } catch (Throwable $e) {
            error_log('Windows system information is not available: ' . $e->getMessage());
            $kernel = null;
        }
    }
    return $kernel;
}

/** Bytes of memory: array(total, free). */
function FPPWindowsMemory()
{
    $k = FPPWindowsKernel();
    if ($k === null) {
        return array(0, 0);
    }
    $m = $k->new('MEMORYSTATUSEX');
    $m->length = FFI::sizeof($m);
    return $k->GlobalMemoryStatusEx(FFI::addr($m)) ? array($m->totalPhys, $m->availPhys) : array(0, 0);
}

/**
 * CPU time since Windows started, in the order of the "cpu" line of /proc/stat:
 * user, nice, system, idle, iowait, irq, softirq.
 */
function FPPWindowsCpuTimes()
{
    $k = FPPWindowsKernel();
    if ($k === null) {
        return array(0, 0, 0, 0, 0, 0, 0);
    }
    $t = $k->new('uint64_t[3]');
    $k->GetSystemTimes(FFI::addr($t[0]), FFI::addr($t[1]), FFI::addr($t[2]));
    // 100 ns units, and the kernel's time includes the idle time.
    return array(intdiv($t[2], 100000), 0, intdiv($t[1] - $t[0], 100000), intdiv($t[0], 100000), 0, 0, 0);
}

/** Percent of the CPU in use since the last call from any page. */
function FPPWindowsCpuUsage()
{
    $file = sys_get_temp_dir() . '/fppd-cpustats.txt';
    $was = array_map('intval', explode(' ', (string) @file_get_contents($file)));
    $now = FPPWindowsCpuTimes();
    if (count($was) != count($now) || array_sum($now) <= array_sum($was)) {
        $was = $now;
        usleep(50000);
        $now = FPPWindowsCpuTimes();
    }
    @file_put_contents($file, implode(' ', $now), LOCK_EX);
    $total = array_sum($now) - array_sum($was);
    return $total > 0 ? 100.0 - 100.0 * ($now[3] - $was[3]) / $total : 0.0;
}

/** Seconds since Windows started. */
function FPPWindowsUptime()
{
    $k = FPPWindowsKernel();
    return $k === null ? 0 : intdiv($k->GetTickCount64(), 1000);
}

/** "Windows 11 Pro (build 26200)". */
function FPPWindowsRelease()
{
    $build = (int) preg_replace('/^build (\d+).*$/', '$1', php_uname('v'));
    // Windows 11 still calls itself 10 everywhere but in the build number.
    $edition = preg_match('/\((?:Windows \d+ ?)?(.*?)(?: Edition)?\)/', php_uname('v'), $m) ? ' ' . trim($m[1]) : '';
    return 'Windows ' . ($build >= 22000 ? '11' : '10') . rtrim($edition) . ' (build ' . $build . ')';
}

/** The serial ports there are now: "COM3", in order of number. */
function FPPWindowsSerialPorts()
{
    static $ports = null;
    static $asked = 0;
    // A page asks several times over; php-cgi keeps this for one request only.
    if ($ports === null || microtime(true) - $asked > 2) {
        exec('reg.exe query "HKLM\\HARDWARE\\DEVICEMAP\\SERIALCOMM" 2>/dev/null', $lines);
        $ports = array();
        foreach ($lines as $line) {
            if (preg_match('/\sREG_SZ\s+(COM[0-9]+)$/', $line, $m)) {
                $ports[] = $m[1];
            }
        }
        natsort($ports);
        $ports = array_values($ports);
        $asked = microtime(true);
    }
    return $ports;
}

/**
 * An adapter's connection name ("Ethernet 2"), the name Windows' settings and
 * fppd use, from net_get_interfaces()'s key (its GUID) and entry.
 */
function FPPWindowsInterfaceName($guid, $info)
{
    static $ip = false;
    if ($ip === false) {
        try {
            $ip = FFI::cdef('
                uint32_t ConvertInterfaceGuidToLuid(const void* guid, uint64_t* luid);
                uint32_t ConvertInterfaceLuidToAlias(const uint64_t* luid, uint16_t* alias, size_t length);
            ', 'iphlpapi.dll');
        } catch (Throwable $e) {
            error_log('Windows interface names are not available: ' . $e->getMessage());
            $ip = null;
        }
    }
    $hex = str_replace(array('{', '}', '-'), '', $guid);
    if ($ip !== null && strlen($hex) == 32 && ctype_xdigit($hex)) {
        // A GUID's first three fields are little-endian in memory.
        $b = hex2bin($hex);
        $b = strrev(substr($b, 0, 4)) . strrev(substr($b, 4, 2)) . strrev(substr($b, 6, 2)) . substr($b, 8);
        $luid = $ip->new('uint64_t[1]');
        $alias = $ip->new('uint16_t[257]');
        if ($ip->ConvertInterfaceGuidToLuid($b, $luid) == 0 && $ip->ConvertInterfaceLuidToAlias($luid, $alias, 257) == 0) {
            $name = iconv('UTF-16LE', 'UTF-8', FFI::string(FFI::cast('char*', FFI::addr($alias[0])), 512));
            $name = explode("\0", (string) $name, 2)[0];
            if ($name !== '') {
                return $name;
            }
        }
    }
    return $info['description'] ?? $guid;
}

/**
 * The network interfaces in use, in the form of "ip -json address" that
 * network_list_interfaces_obj() returns.  Named as Windows' settings name them.
 */
function FPPWindowsInterfaces()
{
    $out = array();
    $index = 0;
    foreach (net_get_interfaces() ?: array() as $name => $i) {
        $index++;
        $label = FPPWindowsInterfaceName($name, $i);
        if (empty($i['up']) || stripos($label, 'loopback') !== false) {
            continue;
        }
        $o = new \stdClass();
        $o->ifindex = $index;
        $o->ifname = $label;
        $o->flags = array('UP', 'LOWER_UP');
        $o->mtu = $i['mtu'] ?? 0;
        $o->operstate = 'UP';
        $o->link_type = 'ether';
        $o->address = strtolower(str_replace('-', ':', $i['mac'] ?? ''));
        $o->addr_info = array();
        foreach ($i['unicast'] ?? array() as $a) {
            if (!isset($a['address'])) {
                continue;
            }
            $v4 = strpos($a['address'], ':') === false;
            $info = new \stdClass();
            $info->family = $v4 ? 'inet' : 'inet6';
            $info->local = $a['address'];
            if ($v4 && isset($a['netmask'])) {
                $info->prefixlen = substr_count(decbin(ip2long($a['netmask'])), '1');
            }
            $info->scope = strncasecmp($a['address'], 'fe80:', 5) === 0 ? 'link' : 'global';
            $o->addr_info[] = $info;
        }
        if (count($o->addr_info) > 0) {
            $out[] = $o;
        }
    }
    return $out;
}

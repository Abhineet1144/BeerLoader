"""Hardware and game sampling for the Monitor page.

Everything is read from /proc, /sys, NVML (loaded with ctypes) and the game's control socket: no subprocesses. A
Sampler only runs while the Monitor page is on screen (MonitorPage starts and stops it), on its own thread, so slow
reads (NVML's PCIe counters take ~20 ms) never block the window. Devices whose runtime power state is "suspended"
are skipped, so watching the page does not wake a sleeping GPU, and NVML is shut down when sampling stops so the
NVIDIA GPU can sleep again.
"""
import ctypes
import json
import os
import re
import socket
import threading
import time

HZ = os.sysconf("SC_CLK_TCK") if hasattr(os, "sysconf") else 100
PAGE = os.sysconf("SC_PAGE_SIZE") if hasattr(os, "sysconf") else 4096


def read(path, default=None):
    try:
        with open(path) as f:
            return f.read().strip()
    except (OSError, UnicodeDecodeError):
        return default


def read_int(path, default=None):
    value = read(path)
    if value is None:
        return default
    try:
        return int(value.split()[0])
    except (ValueError, IndexError):
        return default


def suspended(device_dir):
    """True when the device (or its parent PCI function) is runtime-suspended: reading it would wake it."""
    return read(os.path.join(device_dir, "power", "runtime_status")) == "suspended"


def parse_cpu_list(text):
    cpus = set()
    for part in (text or "").split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            a, b = part.split("-", 1)
            try:
                cpus.update(range(int(a), int(b) + 1))
            except ValueError:
                pass
        else:
            try:
                cpus.add(int(part))
            except ValueError:
                pass
    return cpus


class Rates:
    """Per-second rates of monotonically increasing counters; a counter that went down (reset) gives None once."""

    def __init__(self):
        self.last = {}

    def __call__(self, key, value, now):
        previous = self.last.get(key)
        self.last[key] = (value, now)
        if previous is None or value is None:
            return None
        old, then = previous
        if now <= then or value < old:
            return None
        return (value - old) / (now - then)

    def delta(self, key, value):
        previous = self.last.get(key)
        self.last[key] = (value, 0)
        if previous is None or value is None or value < previous[0]:
            return None
        return value - previous[0]


# ---------------------------------------------------------------------------------------------------- NVIDIA (NVML)

class _Util(ctypes.Structure):
    _fields_ = [("gpu", ctypes.c_uint), ("memory", ctypes.c_uint)]


class _Memory(ctypes.Structure):
    _fields_ = [("total", ctypes.c_ulonglong), ("free", ctypes.c_ulonglong), ("used", ctypes.c_ulonglong)]


class _Process(ctypes.Structure):   # nvmlProcessInfo_v2/v3
    _fields_ = [("pid", ctypes.c_uint), ("used", ctypes.c_ulonglong), ("gi", ctypes.c_uint), ("ci", ctypes.c_uint)]


class _ProcessUtil(ctypes.Structure):   # nvmlProcessUtilizationSample_t
    _fields_ = [("pid", ctypes.c_uint), ("timestamp", ctypes.c_ulonglong), ("sm", ctypes.c_uint),
                ("mem", ctypes.c_uint), ("enc", ctypes.c_uint), ("dec", ctypes.c_uint)]


class _Pci(ctypes.Structure):   # nvmlPciInfo_t (v3 layout)
    _fields_ = [("bus_id_legacy", ctypes.c_char * 16), ("domain", ctypes.c_uint), ("bus", ctypes.c_uint),
                ("device", ctypes.c_uint), ("pci_device_id", ctypes.c_uint), ("pci_subsystem_id", ctypes.c_uint),
                ("bus_id", ctypes.c_char * 32)]


THROTTLE = [(0x1, "idle"), (0x2, "app clocks"), (0x4, "power cap"), (0x8, "hardware slowdown"), (0x10, "sync boost"),
            (0x20, "software thermal"), (0x40, "hardware thermal"), (0x80, "power brake"), (0x100, "display clocks")]


def nvidia_all_suspended():
    """NVIDIA GPUs that are runtime-suspended (laptops): opening NVML would wake them."""
    devices = [d for d in _pci_devices() if read(os.path.join(d, "vendor")) == "0x10de"
               and (read(os.path.join(d, "class")) or "").startswith("0x03")]
    return bool(devices) and all(suspended(d) for d in devices)


def _pci_devices():
    try:
        return [os.path.join("/sys/bus/pci/devices", n) for n in os.listdir("/sys/bus/pci/devices")]
    except OSError:
        return []


class Nvml:
    def __init__(self):
        self.lib = None
        self.devices = []
        self.process_seen = {}
        try:
            lib = ctypes.CDLL("libnvidia-ml.so.1")
        except OSError:
            return
        if lib.nvmlInit_v2() != 0:
            return
        self.lib = lib
        count = ctypes.c_uint(0)
        if lib.nvmlDeviceGetCount_v2(ctypes.byref(count)) != 0:
            count.value = 0
        for i in range(count.value):
            handle = ctypes.c_void_p()
            if lib.nvmlDeviceGetHandleByIndex_v2(i, ctypes.byref(handle)) != 0:
                continue
            name = ctypes.create_string_buffer(96)
            lib.nvmlDeviceGetName(handle, name, 96)
            info = {"handle": handle, "name": name.value.decode(errors="replace"), "index": i}
            for key, kind in (("max_gfx", 0), ("max_mem", 2), ("max_sm", 1), ("max_video", 3)):
                info[key] = self._uint(lib.nvmlDeviceGetMaxClockInfo, handle, kind)
            info["power_limit"] = self._uint(lib.nvmlDeviceGetEnforcedPowerLimit, handle)
            info["pcie_max_gen"] = self._uint(lib.nvmlDeviceGetMaxPcieLinkGeneration, handle)
            info["pcie_max_width"] = self._uint(lib.nvmlDeviceGetMaxPcieLinkWidth, handle)
            driver = ctypes.create_string_buffer(80)
            info["driver"] = driver.value.decode() if lib.nvmlSystemGetDriverVersion(driver, 80) == 0 else ""
            pci = _Pci()
            fn = getattr(lib, "nvmlDeviceGetPciInfo_v3", None)
            if fn and fn(handle, ctypes.byref(pci)) == 0:
                info["bus_id"] = pci.bus_id.decode(errors="replace").lower()
            self.devices.append(info)

    @staticmethod
    def _uint(fn, handle, *args):
        value = ctypes.c_uint(0)
        try:
            return value.value if fn(handle, *args, ctypes.byref(value)) == 0 else None
        except (AttributeError, ctypes.ArgumentError):
            return None

    def shutdown(self):
        if self.lib:
            try:
                self.lib.nvmlShutdown()
            except OSError:
                pass
        self.lib = None
        self.devices = []

    def sample(self):
        out = []
        lib = self.lib
        if not lib:
            return out
        for info in self.devices:
            h = info["handle"]
            d = {"vendor": "NVIDIA", "name": info["name"], "driver": info["driver"], "kind": "nvidia",
                 "max_gfx": info["max_gfx"], "max_mem": info["max_mem"], "power_limit_w":
                 (info["power_limit"] or 0) / 1000 or None, "pcie_max": (info["pcie_max_gen"], info["pcie_max_width"])}
            util = _Util()
            if lib.nvmlDeviceGetUtilizationRates(h, ctypes.byref(util)) == 0:
                d["util"], d["mem_util"] = util.gpu, util.memory
            memory = _Memory()
            if lib.nvmlDeviceGetMemoryInfo(h, ctypes.byref(memory)) == 0:
                d["vram_total"], d["vram_used"] = memory.total, memory.used
            d["temp"] = self._uint(lib.nvmlDeviceGetTemperature, h, 0)
            power = self._uint(lib.nvmlDeviceGetPowerUsage, h)
            d["power_w"] = power / 1000 if power is not None else None
            d["gfx_clock"] = self._uint(lib.nvmlDeviceGetClockInfo, h, 0)
            d["sm_clock"] = self._uint(lib.nvmlDeviceGetClockInfo, h, 1)
            d["mem_clock"] = self._uint(lib.nvmlDeviceGetClockInfo, h, 2)
            d["video_clock"] = self._uint(lib.nvmlDeviceGetClockInfo, h, 3)
            d["fan"] = self._uint(lib.nvmlDeviceGetFanSpeed, h)
            pstate = ctypes.c_int(-1)
            if lib.nvmlDeviceGetPerformanceState(h, ctypes.byref(pstate)) == 0 and pstate.value >= 0:
                d["pstate"] = "P%d" % pstate.value
            d["pcie_gen"] = self._uint(lib.nvmlDeviceGetCurrPcieLinkGeneration, h)
            d["pcie_width"] = self._uint(lib.nvmlDeviceGetCurrPcieLinkWidth, h)
            d["pcie_tx"] = self._uint(lib.nvmlDeviceGetPcieThroughput, h, 0)   # KB/s
            d["pcie_rx"] = self._uint(lib.nvmlDeviceGetPcieThroughput, h, 1)
            for key, fn in (("enc", lib.nvmlDeviceGetEncoderUtilization), ("dec", lib.nvmlDeviceGetDecoderUtilization)):
                value, period = ctypes.c_uint(0), ctypes.c_uint(0)
                if fn(h, ctypes.byref(value), ctypes.byref(period)) == 0:
                    d[key] = value.value
            reasons = ctypes.c_ulonglong(0)
            fn = getattr(lib, "nvmlDeviceGetCurrentClocksEventReasons", None) or \
                getattr(lib, "nvmlDeviceGetCurrentClocksThrottleReasons", None)
            if fn and fn(h, ctypes.byref(reasons)) == 0:
                d["throttle"] = [name for bit, name in THROTTLE if reasons.value & bit and bit != 0x1]
                d["idle"] = bool(reasons.value & 0x1)
            processes = {}
            for name in ("nvmlDeviceGetGraphicsRunningProcesses_v3", "nvmlDeviceGetComputeRunningProcesses_v3"):
                fn = getattr(lib, name, None)
                if not fn:
                    continue
                array = (_Process * 128)()
                count = ctypes.c_uint(128)
                if fn(h, ctypes.byref(count), array) == 0:
                    for p in array[:count.value]:
                        used = p.used if p.used < (1 << 62) else 0   # NVML_VALUE_NOT_AVAILABLE
                        processes[p.pid] = max(processes.get(p.pid, 0), used)
            d["processes"] = processes
            fn = getattr(lib, "nvmlDeviceGetProcessUtilization", None)
            if fn:
                array = (_ProcessUtil * 128)()
                count = ctypes.c_uint(128)
                since = self.process_seen.get(info["index"], 0)
                if fn(h, array, ctypes.byref(count), ctypes.c_ulonglong(since)) == 0:
                    util = {}
                    newest = since
                    for p in array[:count.value]:
                        util[p.pid] = (p.sm, p.mem, p.enc, p.dec)
                        newest = max(newest, p.timestamp)
                    self.process_seen[info["index"]] = newest
                    d["process_util"] = util
            out.append(d)
        return out


# ---------------------------------------------------------------------------------------------------- AMD / Intel

def drm_gpus():
    """sysfs GPUs that are not NVIDIA's (amdgpu, i915, xe): (card dir, driver)."""
    found = []
    try:
        names = sorted(os.listdir("/sys/class/drm"))
    except OSError:
        return found
    for name in names:
        if not re.fullmatch(r"card\d+", name):
            continue
        card = os.path.join("/sys/class/drm", name)
        driver = os.path.basename(os.path.realpath(os.path.join(card, "device", "driver")))
        if driver in ("amdgpu", "i915", "xe", "radeon"):
            found.append((card, driver))
    return found


def pci_name(device_dir):
    vendor = {"0x1002": "AMD", "0x8086": "Intel", "0x10de": "NVIDIA"}.get(read(os.path.join(device_dir, "vendor")), "")
    label = read(os.path.join(device_dir, "label")) or read(os.path.join(device_dir, "product_name"))
    device = read(os.path.join(device_dir, "device"), "")
    return vendor, label or ("%s GPU %s" % (vendor, device)).strip()


def sample_drm(card, driver, rates, now):
    dev = os.path.join(card, "device")
    vendor, name = pci_name(dev)
    d = {"vendor": vendor, "name": name, "kind": driver, "driver": driver}
    if suspended(dev):
        d["sleeping"] = True
        return d
    busy = read_int(os.path.join(dev, "gpu_busy_percent"))
    if busy is not None:
        d["util"] = busy
    mem_busy = read_int(os.path.join(dev, "mem_busy_percent"))
    if mem_busy is not None:
        d["mem_util"] = mem_busy
    for key, file in (("vram_total", "mem_info_vram_total"), ("vram_used", "mem_info_vram_used"),
                      ("gtt_total", "mem_info_gtt_total"), ("gtt_used", "mem_info_gtt_used")):
        value = read_int(os.path.join(dev, file))
        if value is not None:
            d[key] = value
    if driver == "i915":
        d["gfx_clock"] = read_int(os.path.join(card, "gt_act_freq_mhz"))
        d["max_gfx"] = read_int(os.path.join(card, "gt_max_freq_mhz"))
        rc6 = read_int(os.path.join(card, "gt", "gt0", "rc6_residency_ms"))
        rate = rates("rc6:" + card, rc6, now)
        if rate is not None:   # time in the RC6 sleep state: the rest is roughly busy
            d["util"] = max(0, min(100, round(100 - rate / 10)))
    elif driver == "xe":
        for tile in sorted(os_glob(os.path.join(dev, "tile*", "gt*", "freq0", "act_freq"))):
            d["gfx_clock"] = read_int(tile)
            break
    for hw in os_glob(os.path.join(dev, "hwmon", "hwmon*")):
        temp = read_int(os.path.join(hw, "temp1_input"))
        if temp is not None:
            d["temp"] = temp / 1000
        temp = read_int(os.path.join(hw, "temp2_input"))
        if temp is not None and read(os.path.join(hw, "temp2_label")) == "junction":
            d["temp_hotspot"] = temp / 1000
        temp = read_int(os.path.join(hw, "temp3_input"))
        if temp is not None and read(os.path.join(hw, "temp3_label")) == "mem":
            d["temp_mem"] = temp / 1000
        power = read_int(os.path.join(hw, "power1_average")) or read_int(os.path.join(hw, "power1_input"))
        if power is not None:
            d["power_w"] = power / 1e6
        cap = read_int(os.path.join(hw, "power1_cap"))
        if cap:
            d["power_limit_w"] = cap / 1e6
        fan = read_int(os.path.join(hw, "fan1_input"))
        if fan is not None:
            d["fan_rpm"] = fan
        sclk = read_int(os.path.join(hw, "freq1_input"))
        if sclk:
            d["gfx_clock"] = sclk // 1000000
        mclk = read_int(os.path.join(hw, "freq2_input"))
        if mclk:
            d["mem_clock"] = mclk // 1000000
        energy = read_int(os.path.join(hw, "energy1_input"))   # Intel discrete (µJ)
        rate = rates("energy:" + hw, energy, now)
        if rate is not None and "power_w" not in d:
            d["power_w"] = rate / 1e6
    level = read(os.path.join(dev, "power_dpm_force_performance_level"))
    if level:
        d["pstate"] = level
    link_speed = read(os.path.join(dev, "current_link_speed"))
    link_width = read(os.path.join(dev, "current_link_width"))
    if link_speed and link_width and not link_speed.startswith("Unknown") and link_width != "0":
        d["pcie_link"] = "%s x%s" % (link_speed.replace(" PCIe", ""), link_width)
    return d


def os_glob(pattern):
    import glob
    return glob.glob(pattern)


# ---------------------------------------------------------------------------------------------------- the system

class System:
    def __init__(self):
        self.rates = Rates()
        self.cpu_model = ""
        for line in (read("/proc/cpuinfo") or "").splitlines():
            if line.startswith("model name") or line.startswith("Hardware"):
                self.cpu_model = line.split(":", 1)[1].strip()
                break
        self.performance = parse_cpu_list(read("/sys/devices/cpu_core/cpus"))   # Intel hybrid: P cores
        self.efficient = parse_cpu_list(read("/sys/devices/cpu_atom/cpus"))      # and E cores
        self.cpu_prev = {}
        self.sensors = []
        self.sensors_at = 0
        self.nvml = None
        self.nvml_retry = 0
        self.drm = drm_gpus()
        self.governor = read("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor")
        self.epp = read("/sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference")

    def close(self):
        if self.nvml:
            self.nvml.shutdown()
        self.nvml = None

    # CPU ---------------------------------------------------------------------------------------------------------
    def cpu(self, now):
        out = {"model": self.cpu_model, "governor": self.governor, "epp": self.epp}
        cores = []
        total = None
        stat = read("/proc/stat") or ""
        for line in stat.splitlines():
            parts = line.split()
            if not parts:
                continue
            if parts[0].startswith("cpu"):
                values = [int(v) for v in parts[1:9]]
                idle = values[3] + values[4]
                busy = sum(values) - idle
                prev = self.cpu_prev.get(parts[0])
                self.cpu_prev[parts[0]] = (busy, idle, values)
                usage = kernel = iowait = None
                if prev:
                    db, di = busy - prev[0], idle - prev[1]
                    if db + di > 0:
                        usage = 100 * db / (db + di)
                        kernel = 100 * ((values[2] + values[5] + values[6]) - (prev[2][2] + prev[2][5] + prev[2][6])) / (db + di)
                        iowait = 100 * (values[4] - prev[2][4]) / (db + di)
                if parts[0] == "cpu":
                    total = (usage, kernel, iowait)
                else:
                    index = int(parts[0][3:])
                    cores.append({"index": index, "usage": usage, "kind": "P" if index in self.performance else
                                  "E" if index in self.efficient else ""})
            elif parts[0] == "ctxt":
                out["ctxt"] = self.rates("ctxt", int(parts[1]), now)
            elif parts[0] == "intr":
                out["intr"] = self.rates("intr", int(parts[1]), now)
            elif parts[0] == "processes":
                out["forks"] = self.rates("forks", int(parts[1]), now)
            elif parts[0] == "procs_running":
                out["running"] = int(parts[1])
            elif parts[0] == "procs_blocked":
                out["blocked"] = int(parts[1])
        freqs = []
        for core in cores:
            base = "/sys/devices/system/cpu/cpu%d" % core["index"]
            khz = read_int(base + "/cpufreq/scaling_cur_freq")
            core["mhz"] = khz // 1000 if khz else None
            if khz:
                freqs.append(khz // 1000)
            throttle = read_int(base + "/thermal_throttle/core_throttle_count")
            if throttle is not None:
                core["throttles"] = throttle
        out["cores"] = cores
        if total:
            out["usage"], out["kernel"], out["iowait"] = total
        if freqs:
            out["mhz_avg"], out["mhz_max"] = sum(freqs) / len(freqs), max(freqs)
        load = (read("/proc/loadavg") or "").split()
        if len(load) >= 3:
            out["load"] = tuple(float(v) for v in load[:3])
        out["psi"] = self.psi("cpu")
        return out

    @staticmethod
    def psi(kind):
        text = read("/proc/pressure/" + kind)
        if not text:
            return None
        result = {}
        for line in text.splitlines():
            parts = line.split()
            for item in parts[1:]:
                if item.startswith("avg10="):
                    result[parts[0]] = float(item[6:])
        return result

    # memory ------------------------------------------------------------------------------------------------------
    def memory(self, now):
        info = {}
        for line in (read("/proc/meminfo") or "").splitlines():
            key, _, rest = line.partition(":")
            try:
                info[key] = int(rest.split()[0]) * 1024
            except (ValueError, IndexError):
                pass
        out = {k: info.get(k) for k in ("MemTotal", "MemFree", "MemAvailable", "Buffers", "Cached", "SwapCached",
                                        "SwapTotal", "SwapFree", "Dirty", "Writeback", "Shmem", "SReclaimable",
                                        "SUnreclaim", "Committed_AS", "CommitLimit", "AnonPages", "Mapped",
                                        "PageTables", "AnonHugePages", "HugePages_Total", "Hugepagesize", "Mlocked",
                                        "Zswap", "Zswapped", "KernelStack")}
        vm = {}
        for line in (read("/proc/vmstat") or "").splitlines():
            key, _, value = line.partition(" ")
            if key in ("pgmajfault", "pswpin", "pswpout", "pgfault", "oom_kill", "pgsteal_kswapd", "pgsteal_direct"):
                try:
                    vm[key] = int(value)
                except ValueError:
                    pass
        out["major_faults"] = self.rates("pgmajfault", vm.get("pgmajfault"), now)
        out["faults"] = self.rates("pgfault", vm.get("pgfault"), now)
        out["swap_in"] = self.rates("pswpin", vm.get("pswpin"), now)
        out["swap_out"] = self.rates("pswpout", vm.get("pswpout"), now)
        out["reclaim"] = self.rates("steal", (vm.get("pgsteal_kswapd") or 0) + (vm.get("pgsteal_direct") or 0), now)
        out["oom_kills"] = vm.get("oom_kill")
        out["psi"] = self.psi("memory")
        zram = []
        for dev in os_glob("/sys/block/zram*"):
            stat = (read(os.path.join(dev, "mm_stat")) or "").split()
            if len(stat) >= 3 and int(stat[0]):
                zram.append({"name": os.path.basename(dev), "data": int(stat[0]), "compressed": int(stat[1]),
                             "used": int(stat[2])})
        out["zram"] = zram
        return out

    # GPUs --------------------------------------------------------------------------------------------------------
    def gpus(self, now):
        out = []
        if self.nvml is None and now >= self.nvml_retry:
            if nvidia_all_suspended():
                self.nvml_retry = now + 5
                out.append({"vendor": "NVIDIA", "name": "NVIDIA GPU", "kind": "nvidia", "sleeping": True})
            else:
                self.nvml = Nvml()
                if not self.nvml.lib:
                    self.nvml = None
                    self.nvml_retry = now + 30
        if self.nvml:
            out.extend(self.nvml.sample())
        for card, driver in self.drm:
            out.append(sample_drm(card, driver, self.rates, now))
        return out

    # storage -----------------------------------------------------------------------------------------------------
    def disks(self, now):
        out = []
        sector = 512
        for line in (read("/proc/diskstats") or "").splitlines():
            parts = line.split()
            if len(parts) < 14:
                continue
            name = parts[2]
            if not os.path.isdir("/sys/block/" + name) or re.match(r"(loop|ram|fd|sr)\d", name):
                continue
            reads, rsect, writes, wsect, ticks = int(parts[3]), int(parts[5]), int(parts[7]), int(parts[9]), int(parts[12])
            inflight = int(parts[11])
            base = "/sys/block/" + name
            model = read(base + "/device/model") or read(base + "/dm/name") or ""
            disk = {"name": name, "model": model.strip(), "rotational": read(base + "/queue/rotational") == "1",
                    "size": (read_int(base + "/size", 0) or 0) * sector,
                    "read": self.rates("dr:" + name, rsect * sector, now),
                    "write": self.rates("dw:" + name, wsect * sector, now),
                    "riops": self.rates("dri:" + name, reads, now), "wiops": self.rates("dwi:" + name, writes, now),
                    "inflight": inflight}
            busy = self.rates("dt:" + name, ticks, now)
            disk["busy"] = min(100.0, busy / 10) if busy is not None else None
            if name.startswith("nvme"):
                ctrl = re.sub(r"n\d+$", "", name)
                for hw in os_glob("/sys/class/nvme/%s/hwmon*" % ctrl) or os_glob(base + "/device/hwmon/hwmon*"):
                    temp = read_int(os.path.join(hw, "temp1_input"))
                    if temp is not None:
                        disk["temp"] = temp / 1000
            else:
                for hw in os_glob(base + "/device/hwmon/hwmon*"):   # drivetemp (SATA), when loaded
                    temp = read_int(os.path.join(hw, "temp1_input"))
                    if temp is not None:
                        disk["temp"] = temp / 1000
            if name.startswith("zram") and not disk["size"]:
                continue
            out.append(disk)
        return out

    @staticmethod
    def mounts():
        local = {"ext4", "ext3", "ext2", "btrfs", "xfs", "f2fs", "ntfs", "ntfs3", "fuseblk", "vfat", "exfat", "zfs",
                 "bcachefs", "jfs", "reiserfs"}
        seen = set()
        out = []
        for line in (read("/proc/self/mounts") or "").splitlines():
            parts = line.split()
            if len(parts) < 3 or parts[2] not in local or parts[0] in seen:
                continue
            seen.add(parts[0])
            path = parts[1].replace("\\040", " ")
            try:
                st = os.statvfs(path)
            except OSError:
                continue
            total = st.f_blocks * st.f_frsize
            if not total:
                continue
            out.append({"device": os.path.basename(parts[0]), "path": path, "type": parts[2], "total": total,
                        "free": st.f_bavail * st.f_frsize})
        return out

    # network -----------------------------------------------------------------------------------------------------
    def network(self, now):
        out = []
        wireless = {}
        for line in (read("/proc/net/wireless") or "").splitlines()[2:]:
            parts = line.split()
            if len(parts) >= 4:
                try:
                    wireless[parts[0].rstrip(":")] = float(parts[3].rstrip("."))
                except ValueError:
                    pass
        for line in (read("/proc/net/dev") or "").splitlines()[2:]:
            name, _, rest = line.partition(":")
            name = name.strip()
            parts = rest.split()
            if name == "lo" or len(parts) < 16:
                continue
            rx, tx = int(parts[0]), int(parts[8])
            base = "/sys/class/net/" + name
            state = read(base + "/operstate")
            item = {"name": name, "state": state, "rx": self.rates("rx:" + name, rx, now),
                    "tx": self.rates("tx:" + name, tx, now), "rx_total": rx, "tx_total": tx,
                    "virtual": not os.path.exists(base + "/device"),
                    "errors": int(parts[2]) + int(parts[10]), "drops": int(parts[3]) + int(parts[11])}
            if state == "up":
                speed = read_int(base + "/speed")
                if speed and speed > 0:
                    item["speed"] = speed
            if name in wireless:
                item["signal_dbm"] = wireless[name]
            out.append(item)
        return out

    # sensors -----------------------------------------------------------------------------------------------------
    def _scan_sensors(self):
        sensors = []
        for hw in sorted(os_glob("/sys/class/hwmon/hwmon*")):
            chip = read(os.path.join(hw, "name"), "?")
            if chip in ("nvme", "amdgpu", "i915", "xe"):   # shown with their disk / GPU
                continue
            device = os.path.realpath(os.path.join(hw, "device")) if os.path.exists(os.path.join(hw, "device")) else None
            for entry in sorted(os.listdir(hw)):
                m = re.fullmatch(r"(temp|fan|power|in|curr)(\d+)_(input|average)", entry)
                if not m:
                    continue
                kind, number = m.group(1), m.group(2)
                label = read(os.path.join(hw, "%s%s_label" % (kind, number))) or "%s%s" % (kind, number)
                sensors.append({"chip": chip, "label": label, "kind": kind, "path": os.path.join(hw, entry),
                                "device": device,
                                "crit": read_int(os.path.join(hw, "%s%s_crit" % (kind, number))) if kind == "temp" else None})
        return sensors

    def sensor_values(self, now):
        if now - self.sensors_at > 30:
            self.sensors = self._scan_sensors()
            self.sensors_at = now
        out = []
        for s in self.sensors:
            if s["device"] and suspended(s["device"]):
                continue
            raw = read_int(s["path"])
            if raw is None:
                continue
            scale = {"temp": 1000, "fan": 1, "power": 1e6, "in": 1000, "curr": 1000}[s["kind"]]
            out.append({"chip": s["chip"], "label": s["label"], "kind": s["kind"], "value": raw / scale,
                        "crit": s["crit"] / 1000 if s["crit"] else None})
        return out

    def power(self, now):
        out = {"supplies": []}
        for supply in os_glob("/sys/class/power_supply/*"):
            kind = read(os.path.join(supply, "type"))
            if kind == "Battery":
                item = {"name": os.path.basename(supply), "kind": kind, "capacity": read_int(os.path.join(supply, "capacity")),
                        "status": read(os.path.join(supply, "status"))}
                watts = read_int(os.path.join(supply, "power_now"))
                if watts is None:
                    current, voltage = read_int(os.path.join(supply, "current_now")), read_int(os.path.join(supply, "voltage_now"))
                    if current is not None and voltage is not None:
                        watts = current * voltage / 1e6
                item["watts"] = watts / 1e6 if watts is not None else None
                out["supplies"].append(item)
            elif kind == "Mains":
                out["supplies"].append({"name": os.path.basename(supply), "kind": kind,
                                        "online": read(os.path.join(supply, "online")) == "1"})
        energy = read_int("/sys/class/powercap/intel-rapl:0/energy_uj")   # root-only on most systems
        rate = self.rates("rapl", energy, now)
        if rate is not None:
            out["cpu_package_w"] = rate / 1e6
        profile = read("/sys/firmware/acpi/platform_profile")
        if profile:
            out["profile"] = profile
        return out

    def sample(self, now, slow):
        data = {"cpu": self.cpu(now), "memory": self.memory(now), "gpus": self.gpus(now), "disks": self.disks(now),
                "network": self.network(now), "sensors": self.sensor_values(now), "power": self.power(now)}
        if slow:
            data["mounts"] = self.mounts()
        return data


# ---------------------------------------------------------------------------------------------------- one game

class Game:
    """A running game: /proc for the process and its threads, the control socket for frames and GPU memory."""

    def __init__(self, pid, socket_path):
        self.pid = pid
        self.path = socket_path
        self.sock = None
        self.buffer = b""
        self.rates = Rates()
        self.threads = {}
        self.supports_monitor = True

    def close(self):
        if self.sock:
            try:
                self.sock.close()
            except OSError:
                pass
        self.sock = None

    def request(self, message):
        for attempt in (0, 1):
            try:
                if self.sock is None:
                    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    s.settimeout(1.0)
                    s.connect(self.path)
                    self.sock, self.buffer = s, b""
                self.sock.sendall((json.dumps(message) + "\n").encode())
                while b"\n" not in self.buffer:
                    chunk = self.sock.recv(262144)
                    if not chunk:
                        raise OSError("closed")
                    self.buffer += chunk
                line, self.buffer = self.buffer.split(b"\n", 1)
                return json.loads(line)
            except (OSError, ValueError):
                self.close()
                if attempt:
                    return None
        return None

    def process(self, now):
        base = "/proc/%d" % self.pid
        stat = read(base + "/stat")
        if not stat:
            return None
        fields = stat.rsplit(")", 1)[1].split()
        out = {"state": fields[0], "threads": int(fields[17])}
        ticks = int(fields[11]) + int(fields[12])
        cpu = self.rates("cpu", ticks, now)
        out["cpu"] = cpu * 100 / HZ if cpu is not None else None          # percent of one core
        out["minor_faults"] = self.rates("minflt", int(fields[7]), now)
        out["major_faults"] = self.rates("majflt", int(fields[9]), now)
        status = {}
        for line in (read(base + "/status") or "").splitlines():
            key, _, rest = line.partition(":")
            status[key] = rest.strip()

        def kb(key):
            try:
                return int(status.get(key, "0 kB").split()[0]) * 1024
            except (ValueError, IndexError):
                return None
        for key in ("VmRSS", "RssAnon", "RssFile", "RssShmem", "VmSwap", "VmHWM", "VmSize", "VmLck"):
            out[key] = kb(key)
        try:
            out["ctx_voluntary"] = self.rates("vcs", int(status.get("voluntary_ctxt_switches", 0)), now)
            out["ctx_forced"] = self.rates("ics", int(status.get("nonvoluntary_ctxt_switches", 0)), now)
        except ValueError:
            pass
        io = {}
        for line in (read(base + "/io") or "").splitlines():
            key, _, value = line.partition(":")
            try:
                io[key] = int(value)
            except ValueError:
                pass
        out["disk_read"] = self.rates("rb", io.get("read_bytes"), now)
        out["disk_write"] = self.rates("wb", io.get("write_bytes"), now)
        out["io_read"] = self.rates("rc", io.get("rchar"), now)
        out["io_write"] = self.rates("wc", io.get("wchar"), now)
        try:
            out["fds"] = len(os.listdir(base + "/fd"))
        except OSError:
            out["fds"] = None
        # memory cap (the manager's systemd-run scope)
        cgroup = (read(base + "/cgroup") or "").split("::", 1)[-1].strip()
        if cgroup:
            limit = read("/sys/fs/cgroup%s/memory.max" % cgroup)
            if limit and limit != "max":
                out["cap"] = int(limit)
                out["cap_used"] = read_int("/sys/fs/cgroup%s/memory.current" % cgroup)
        # threads
        threads = []
        states = {}
        seen = set()
        try:
            tids = os.listdir(base + "/task")
        except OSError:
            tids = []
        for tid in tids:
            text = read("%s/task/%s/stat" % (base, tid))
            if not text:
                continue
            name = text[text.find("(") + 1:text.rfind(")")]
            f = text.rsplit(")", 1)[1].split()
            seen.add(tid)
            t = int(f[11]) + int(f[12])
            previous = self.threads.get(tid)
            self.threads[tid] = (t, now)
            usage = None
            if previous and now > previous[1] and t >= previous[0]:
                usage = (t - previous[0]) * 100 / HZ / (now - previous[1])
            states[f[0]] = states.get(f[0], 0) + 1
            threads.append({"tid": int(tid), "name": name, "state": f[0], "cpu": usage,
                            "core": int(f[36]) if len(f) > 36 else None})
        for tid in list(self.threads):
            if tid not in seen:
                del self.threads[tid]
        threads.sort(key=lambda t: -(t["cpu"] or 0))
        groups = {}
        for t in threads:
            key = re.sub(r"[\s_#-]*\d+$", "", t["name"]) or t["name"]
            g = groups.setdefault(key, [0, 0.0])
            g[0] += 1
            g[1] += t["cpu"] or 0
        out["top_threads"] = threads[:14]
        out["thread_groups"] = sorted(([k, n, c] for k, (n, c) in groups.items()), key=lambda g: -g[2])[:10]
        out["thread_states"] = states
        out["busy_threads"] = sum(1 for t in threads if (t["cpu"] or 0) >= 50)
        return out

    def loader(self, now):
        if self.supports_monitor:
            reply = self.request({"cmd": "monitor"})
            if reply and reply.get("ok"):
                memory = reply.get("gpu_memory") or {}
                totals = memory.get("totals") or {}
                frames = reply.get("frames", 0)
                rate_frames = self.rates.delta("frames", frames)
                reply["rates"] = {key: self.rates("t:" + key, value, now) for key, value in totals.items()}
                reply["per_frame"] = {}
                if rate_frames:
                    for key, value in totals.items():
                        d = self.rates.delta("f:" + key, value)
                        if d is not None:
                            reply["per_frame"][key] = d / rate_frames
                else:
                    for key, value in totals.items():
                        self.rates.delta("f:" + key, value)
                return reply
            if reply and reply.get("error") == "unknown cmd":
                self.supports_monitor = False
        status = self.request({"cmd": "status"})
        if status and status.get("ok"):
            return {"ok": True, "old_loader": True, "fps": status.get("fps"), "frames": status.get("frames"),
                    "fps_limit": status.get("fps_limit")}
        return None


class Sampler:
    """Runs System (and a Game when one is chosen) on a worker thread every `interval` seconds and hands each
    sample to `deliver` on the GTK main loop (through GLib.idle_add)."""

    def __init__(self, deliver, idle_add):
        self.deliver = deliver
        self.idle_add = idle_add
        self.interval = 1.0
        self.game_target = None     # (pid, socket path)
        self.thread = None
        self.stop_event = threading.Event()
        self.wake = threading.Event()

    def set_game(self, pid, path):
        self.game_target = (pid, path) if pid else None
        self.wake.set()

    def start(self):
        if self.thread and self.thread.is_alive():
            return
        self.stop_event = threading.Event()
        self.thread = threading.Thread(target=self._run, args=(self.stop_event,), name="beer-monitor", daemon=True)
        self.thread.start()

    def stop(self):
        self.stop_event.set()
        self.wake.set()

    def _run(self, stop):
        system = System()
        game = None
        tick = 0
        try:
            while not stop.is_set():
                started = time.monotonic()
                target = self.game_target
                if target and (not game or (game.pid, game.path) != target):
                    if game:
                        game.close()
                    game = Game(*target)
                elif not target and game:
                    game.close()
                    game = None
                data = system.sample(started, slow=tick % 5 == 0)
                if game:
                    data["game"] = {"pid": game.pid, "process": game.process(started), "loader": game.loader(started)}
                data["at"] = started
                data["took"] = time.monotonic() - started
                tick += 1
                if stop.is_set():
                    break
                self.idle_add(self.deliver, data)
                self.wake.clear()
                self.wake.wait(max(0.05, self.interval - (time.monotonic() - started)))
        finally:
            if game:
                game.close()
            system.close()

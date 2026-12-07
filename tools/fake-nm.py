#!/usr/bin/env python3
"""A fake NetworkManager for the sim's Settings > Wi-Fi (src/net/wifi.h), on a
private D-Bus of its own -- never the desktop's system bus, whose real
NetworkManager would join and drop this machine's networks.

    python3 tools/fake-nm.py             starts the bus, prints its address
    RPOD_WIFI_BUS='<that address>' make sim

    python3 tools/fake-nm.py ADDRESS     on a bus that's already running

It does what rPod uses: the ObjectManager snapshot and its signals, one
Wi-Fi device (and an Ethernet one to skip), access points, saved profiles
(GetSettings, Delete, Updated), ActivateConnection, AddAndActivateConnection,
Device.Disconnect, RequestScan and WirelessEnabled -- with the states and
reasons NetworkManager goes through, a wrong password failing the way it
does with no secret agent (NO_SECRETS).

The networks: "Home Network" (WPA2, saved, connected at start; password
"correct horse"), "Neighbours 5G" (WPA3, "letmein!"), "Cafe" open,
"Garden" Enhanced Open, "Office" (802.1X), "Old Router" (WEP), one with a
non-UTF-8 name (WPA2, "password1"), "#hashtag" (WPA2, "hashtag123"), a
hidden one and an ad-hoc one (neither listed); saved, out of range:
"Holiday Cottage" (and a wired profile and a hotspot, neither Wi-Fi to
rPod).

Commands on stdin:
    off | on                     Wi-Fi switched off/on from elsewhere
    rfkill on|off                the hardware switch blocks it, or not
    add SSID KIND [STRENGTH [PASSWORD]]   KIND: open owe psk sae mixed eap wep
    remove SSID                  out of range
    strength SSID N
    password SSID NEW            the router's password changes
    drop                         the connection drops
    restart                      NetworkManager goes away for 2 s
    list
    quit

Environment: FAKE_NM_DENY=1 refuses every change the way NetworkManager
does without the polkit rule (system/network/); FAKE_NM_DELAY=seconds is how
long a connect takes (1.5); FAKE_NM_REVERSE=1 sends a failed connect's
active-connection signal before the device's.
"""

import itertools
import os
import shlex
import signal
import subprocess
import sys
import tempfile
import time
import uuid

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

NM = "org.freedesktop.NetworkManager"
NM_PATH = "/org/freedesktop/NetworkManager"
DEVICE = NM + ".Device"
WIRELESS = NM + ".Device.Wireless"
AP_IFACE = NM + ".AccessPoint"
ACTIVE = NM + ".Connection.Active"
SETTINGS = NM + ".Settings"
SETTINGS_CONN = NM + ".Settings.Connection"
PROPS = "org.freedesktop.DBus.Properties"
OM = "org.freedesktop.DBus.ObjectManager"

DENY = os.environ.get("FAKE_NM_DENY") == "1"
DELAY_MS = int(float(os.environ.get("FAKE_NM_DELAY", "1.5")) * 1000)
REVERSE = os.environ.get("FAKE_NM_REVERSE") == "1"

# NM80211ApFlags / NM80211ApSecurityFlags.
PRIVACY = 0x1
CCMP = 0x8 | 0x80
KM_PSK, KM_8021X, KM_SAE, KM_OWE = 0x100, 0x200, 0x400, 0x800
KINDS = {
    "open": (0, 0),
    "owe": (0, CCMP | KM_OWE),
    "psk": (PRIVACY, CCMP | KM_PSK),
    "sae": (PRIVACY, CCMP | KM_SAE),
    "mixed": (PRIVACY, CCMP | KM_PSK | KM_SAE),
    "eap": (PRIVACY, CCMP | KM_8021X),
    "wep": (PRIVACY, 0),
}
KEY_MGMT = {"owe": "owe", "psk": "wpa-psk", "mixed": "wpa-psk", "sae": "sae",
            "eap": "wpa-eap", "wep": "none", "open": None}

# NMDeviceState, NMActiveConnectionState, and the reasons used.
DEV_UNAVAILABLE, DEV_DISCONNECTED, DEV_PREPARE, DEV_CONFIG = 20, 30, 40, 50
DEV_IP_CONFIG, DEV_ACTIVATED, DEV_DEACTIVATING, DEV_FAILED = 70, 100, 110, 120
AC_ACTIVATING, AC_ACTIVATED, AC_DEACTIVATING, AC_DEACTIVATED = 1, 2, 3, 4
R_DEV_NO_SECRETS, R_DEV_SSID_NOT_FOUND, R_DEV_SUPPLICANT_DISCONNECT = 7, 53, 8
R_DEV_USER, R_DEV_NEW_ACTIVATION = 39, 60
R_AC_USER, R_AC_DEVICE_DISCONNECTED, R_AC_REMOVED = 2, 3, 11


def ao(paths):
    return dbus.Array([dbus.ObjectPath(p) for p in paths], signature="o")


def boottime_ms():
    return int(time.clock_gettime(time.CLOCK_BOOTTIME) * 1000)


def ssid_text(ssid):
    return ssid.decode("utf-8", "replace")


def log(*args):
    print("fake-nm:", *args, flush=True)


def denied():
    return dbus.exceptions.DBusException(
        "Not authorized to control networking.", name=NM + ".PermissionDenied")


class Obj(dbus.service.Object):
    """An exported object with properties, listed by the ObjectManager."""

    def __init__(self, fake, path, ifaces):
        self.fake = fake
        self.path = path
        self.ifaces = ifaces
        dbus.service.Object.__init__(self, fake.bus, path)
        fake.objects[path] = self
        fake.manager.InterfacesAdded(path, self.ifaces)

    def drop(self):
        self.fake.objects.pop(self.path, None)
        self.fake.manager.InterfacesRemoved(self.path, dbus.Array(list(self.ifaces), signature="s"))
        self.remove_from_connection()

    def update(self, iface, **changes):
        self.ifaces[iface].update(changes)
        self.PropertiesChanged(iface, dbus.Dictionary(changes, signature="sv"),
                               dbus.Array([], signature="s"))

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, iface, name):
        return self.ifaces[iface][name]

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        return dbus.Dictionary(self.ifaces.get(iface, {}), signature="sv")

    @dbus.service.method(PROPS, in_signature="ssv")
    def Set(self, iface, name, value):
        raise dbus.exceptions.DBusException("read-only", name="org.freedesktop.DBus.Error.PropertyReadOnly")

    @dbus.service.signal(PROPS, signature="sa{sv}as")
    def PropertiesChanged(self, iface, changed, invalidated):
        pass


class Manager(dbus.service.Object):
    def __init__(self, fake):
        self.fake = fake
        dbus.service.Object.__init__(self, fake.bus, "/org/freedesktop")

    @dbus.service.method(OM, out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        return {o.path: o.ifaces for o in self.fake.objects.values()}

    @dbus.service.signal(OM, signature="oa{sa{sv}}")
    def InterfacesAdded(self, path, ifaces):
        pass

    @dbus.service.signal(OM, signature="oas")
    def InterfacesRemoved(self, path, ifaces):
        pass


class NetworkManager(Obj):
    def __init__(self, fake):
        Obj.__init__(self, fake, NM_PATH, {NM: {
            "Version": dbus.String("1.52.0-fake"),
            "WirelessEnabled": dbus.Boolean(True),
            "WirelessHardwareEnabled": dbus.Boolean(True),
            "Devices": ao([]),
            "ActiveConnections": ao([]),
            "State": dbus.UInt32(70),
        }})

    @dbus.service.method(PROPS, in_signature="ssv")
    def Set(self, iface, name, value):
        if iface != NM or name != "WirelessEnabled":
            raise dbus.exceptions.DBusException("read-only", name="org.freedesktop.DBus.Error.PropertyReadOnly")
        if DENY:
            raise denied()
        self.fake.set_enabled(bool(value))

    @dbus.service.method(NM, in_signature="ooo", out_signature="o")
    def ActivateConnection(self, conn, device, specific):
        if DENY:
            raise denied()
        profile = self.fake.objects.get(str(conn))
        if not isinstance(profile, Profile):
            raise dbus.exceptions.DBusException("Connection not found", name=NM + ".UnknownConnection")
        if not self.fake.wifi_on() or self.fake.net(profile.ssid) is None:
            raise dbus.exceptions.DBusException(
                "No suitable device found for this connection (device wlan0 not available "
                "because profile is not compatible with device (SSID not found in scan list)).",
                name=NM + ".UnknownConnection")
        return dbus.ObjectPath(self.fake.activate(profile).path)

    @dbus.service.method(NM, in_signature="a{sa{sv}}oo", out_signature="oo", byte_arrays=True)
    def AddAndActivateConnection(self, settings, device, specific):
        if DENY:
            raise denied()
        conn = settings.get("connection", {})
        wifi = settings.get("802-11-wireless", {})
        sec = settings.get("802-11-wireless-security", {})
        ssid = bytes(wifi.get("ssid", b""))
        if str(conn.get("type", "")) != "802-11-wireless" or not ssid:
            raise dbus.exceptions.DBusException("connection.type: property is invalid", name=NM + ".Settings.InvalidProperty")
        psk = str(sec["psk"]) if "psk" in sec else None
        key_mgmt = str(sec["key-mgmt"]) if "key-mgmt" in sec else None
        if key_mgmt == "wpa-psk" and not (psk and (8 <= len(psk) <= 63 or len(psk) == 64)):
            raise dbus.exceptions.DBusException("802-11-wireless-security.psk: property is invalid",
                                                name=NM + ".Settings.InvalidProperty")
        if not self.fake.wifi_on() or self.fake.net(ssid) is None:
            raise dbus.exceptions.DBusException("No compatible access point", name=NM + ".UnknownConnection")
        profile = self.fake.add_profile(str(conn.get("id", ssid_text(ssid))), ssid, key_mgmt, psk)
        log("new profile", profile.path, repr(ssid_text(ssid)), key_mgmt)
        return dbus.ObjectPath(profile.path), dbus.ObjectPath(self.fake.activate(profile).path)

    @dbus.service.method(NM, in_signature="o")
    def DeactivateConnection(self, path):
        if DENY:
            raise denied()
        ac = self.fake.active
        if ac is None or ac.path != str(path):
            raise dbus.exceptions.DBusException("Not active", name=NM + ".ConnectionNotActive")
        self.fake.deactivate(R_DEV_USER, R_AC_USER)


class Device(Obj):
    def __init__(self, fake, n, ifname, dtype, wireless):
        ifaces = {DEVICE: {
            "Interface": dbus.String(ifname),
            "DeviceType": dbus.UInt32(dtype),
            "State": dbus.UInt32(DEV_DISCONNECTED),
            "StateReason": dbus.Struct((dbus.UInt32(DEV_DISCONNECTED), dbus.UInt32(0)), signature="uu"),
            "ActiveConnection": dbus.ObjectPath("/"),
            "Managed": dbus.Boolean(True),
        }}
        if wireless:
            ifaces[WIRELESS] = {
                "AccessPoints": ao([]),
                "ActiveAccessPoint": dbus.ObjectPath("/"),
                "LastScan": dbus.Int64(boottime_ms()),
                "HwAddress": dbus.String("2C:CF:67:00:00:01"),
            }
        Obj.__init__(self, fake, "%s/Devices/%d" % (NM_PATH, n), ifaces)

    def set_state(self, state, reason):
        old = int(self.ifaces[DEVICE]["State"])
        if old == state:
            return
        self.update(DEVICE, State=dbus.UInt32(state),
                    StateReason=dbus.Struct((dbus.UInt32(state), dbus.UInt32(reason)), signature="uu"))
        self.StateChanged(state, old, reason)

    @dbus.service.signal(DEVICE, signature="uuu")
    def StateChanged(self, new, old, reason):
        pass

    @dbus.service.method(DEVICE)
    def Disconnect(self):
        if DENY:
            raise denied()
        if self.fake.active is None:
            raise dbus.exceptions.DBusException("This device is not active", name=DEVICE + ".NotActive")
        self.fake.autoconnect_blocked = True
        self.fake.deactivate(R_DEV_USER, R_AC_USER)

    @dbus.service.method(WIRELESS, in_signature="a{sv}")
    def RequestScan(self, options):
        if DENY:
            raise denied()
        if not self.fake.wifi_on():
            raise dbus.exceptions.DBusException("Scanning not allowed while unavailable", name=DEVICE + ".NotAllowed")
        if self.fake.scanning:
            raise dbus.exceptions.DBusException("Scanning not allowed immediately following previous scan",
                                                name=DEVICE + ".NotAllowed")
        self.fake.scan()


class AccessPoint(Obj):
    def __init__(self, fake, net, strength):
        flags, rsn = KINDS[net.kind]
        Obj.__init__(self, fake, "%s/AccessPoint/%d" % (NM_PATH, next(fake.ids)), {AP_IFACE: {
            "Ssid": dbus.ByteArray(net.ssid),
            "Flags": dbus.UInt32(flags),
            "WpaFlags": dbus.UInt32(0),
            "RsnFlags": dbus.UInt32(rsn),
            "Strength": dbus.Byte(strength),
            "Mode": dbus.UInt32(net.mode),
            "Frequency": dbus.UInt32(2437),
        }})


class Profile(Obj):
    def __init__(self, fake, name, ssid=None, key_mgmt=None, psk=None, ctype="802-11-wireless", mode=None):
        self.name, self.ssid, self.key_mgmt, self.psk, self.ctype = name, ssid, key_mgmt, psk, ctype
        self.mode = mode or "infrastructure"
        self.uuid = str(uuid.uuid4())
        Obj.__init__(self, fake, "%s/Settings/%d" % (NM_PATH, next(fake.ids)), {SETTINGS_CONN: {
            "Unsaved": dbus.Boolean(False),
            "Flags": dbus.UInt32(0),
            "Filename": dbus.String("/etc/NetworkManager/system-connections/%s.nmconnection" % name),
        }})

    @dbus.service.method(SETTINGS_CONN, out_signature="a{sa{sv}}")
    def GetSettings(self):
        s = {"connection": {"id": dbus.String(self.name), "uuid": dbus.String(self.uuid),
                            "type": dbus.String(self.ctype)},
             "ipv4": {"method": dbus.String("auto")}}
        if self.ssid is not None:
            s["802-11-wireless"] = {"ssid": dbus.ByteArray(self.ssid), "mode": dbus.String(self.mode)}
            if self.key_mgmt is not None:
                # Never the psk: GetSettings leaves secrets out.
                s["802-11-wireless-security"] = {"key-mgmt": dbus.String(self.key_mgmt)}
        return dbus.Dictionary({k: dbus.Dictionary(v, signature="sv") for k, v in s.items()},
                               signature="sa{sv}")

    @dbus.service.method(SETTINGS_CONN)
    def Delete(self):
        if DENY:
            raise denied()
        log("deleted profile", self.path, repr(self.name))
        self.fake.delete_profile(self)

    @dbus.service.signal(SETTINGS_CONN)
    def Updated(self):
        pass


class Active(Obj):
    def __init__(self, fake, profile, device):
        self.profile = profile
        Obj.__init__(self, fake, "%s/ActiveConnection/%d" % (NM_PATH, next(fake.ids)), {ACTIVE: {
            "Connection": dbus.ObjectPath(profile.path),
            "SpecificObject": dbus.ObjectPath("/"),
            "Id": dbus.String(profile.name),
            "Uuid": dbus.String(profile.uuid),
            "Type": dbus.String("802-11-wireless"),
            "Devices": ao([device.path]),
            "State": dbus.UInt32(0),
            "StateFlags": dbus.UInt32(0),
            "Default": dbus.Boolean(False),
        }})

    def state(self):
        return int(self.ifaces[ACTIVE]["State"])

    def set_state(self, state, reason):
        self.update(ACTIVE, State=dbus.UInt32(state))
        self.StateChanged(state, reason)

    @dbus.service.signal(ACTIVE, signature="uu")
    def StateChanged(self, state, reason):
        pass


class Net:
    """A network on the air: one SSID, one or more access points."""

    def __init__(self, ssid, kind, strengths, password=None, mode=2):
        self.ssid = ssid if isinstance(ssid, bytes) else ssid.encode()
        self.kind, self.strengths, self.password, self.mode = kind, list(strengths), password, mode
        self.aps = []


class Fake:
    def __init__(self, bus):
        self.bus = bus
        self.ids = itertools.count(1)
        self.objects = {}
        self.active = None
        self.autoconnect_blocked = False
        self.scanning = False
        self.nets = [
            Net("Home Network", "psk", [82, 58], "correct horse"),
            Net("Neighbours 5G", "sae", [41], "letmein!"),
            Net("Cafe", "open", [55]),
            Net("Garden", "owe", [64]),
            Net("Office", "eap", [33]),
            Net("Old Router", "wep", [20]),
            Net(b"\xffRouter-\xe9t\xe9", "psk", [25], "password1"),
            Net("#hashtag", "psk", [15], "hashtag123"),
            Net(b"", "psk", [70], "hidden-pass"),
            Net("Ad-hoc Party", "open", [50], mode=1),
        ]
        self.start()

    def start(self):
        self.bus.request_name(NM)
        self.manager = Manager(self)
        self.nm = NetworkManager(self)
        self.eth = Device(self, 1, "eth0", 1, False)
        self.dev = Device(self, 2, "wlan0", 2, True)
        self.nm.update(NM, Devices=ao([self.eth.path, self.dev.path]))
        Obj(self, NM_PATH + "/Settings", {SETTINGS: {"Connections": ao([])}})
        self.profiles = []
        self.add_profile("Home Network", b"Home Network", "wpa-psk", "correct horse")
        self.add_profile("Holiday Cottage", b"Holiday Cottage", "wpa-psk", "seaside2024")
        self.add_profile("Wired connection 1", None, ctype="802-3-ethernet")
        self.add_profile("Hotspot", b"rPod", "wpa-psk", "hotspot123", mode="ap")
        self.show_aps()
        self.autoconnect()

    def stop(self):
        self.active = None
        for obj in list(self.objects.values()):
            obj.remove_from_connection()
        self.objects.clear()
        self.manager.remove_from_connection()
        self.bus.release_name(NM)
        for net in self.nets:
            net.aps = []

    # --- state --------------------------------------------------------------

    def wifi_on(self):
        return bool(self.nm.ifaces[NM]["WirelessEnabled"]) and bool(self.nm.ifaces[NM]["WirelessHardwareEnabled"])

    def net(self, ssid):
        for net in self.nets:
            if net.ssid == ssid and net.aps:
                return net
        return None

    def find_net(self, ssid):
        for net in self.nets:
            if net.ssid == ssid.encode() or ssid_text(net.ssid) == ssid:
                return net
        return None

    def show_aps(self):
        if self.wifi_on():
            for net in self.nets:
                if not net.aps:
                    net.aps = [AccessPoint(self, net, s) for s in net.strengths]
        self.dev.update(WIRELESS, AccessPoints=ao([ap.path for net in self.nets for ap in net.aps]))

    def hide_aps(self, net=None):
        for n in self.nets if net is None else [net]:
            for ap in n.aps:
                ap.drop()
            n.aps = []
        self.dev.update(WIRELESS, AccessPoints=ao([ap.path for n in self.nets for ap in n.aps]))

    def add_profile(self, name, ssid, key_mgmt=None, psk=None, ctype="802-11-wireless", mode=None):
        p = Profile(self, name, ssid, key_mgmt, psk, ctype, mode)
        self.profiles.append(p)
        self.objects[NM_PATH + "/Settings"].update(SETTINGS, Connections=ao([q.path for q in self.profiles]))
        return p

    def delete_profile(self, profile):
        if self.active is not None and self.active.profile is profile:
            self.deactivate(R_DEV_USER, R_AC_REMOVED)
        self.profiles.remove(profile)
        profile.drop()
        self.objects[NM_PATH + "/Settings"].update(SETTINGS, Connections=ao([q.path for q in self.profiles]))

    def set_enabled(self, on):
        if bool(self.nm.ifaces[NM]["WirelessEnabled"]) == on:
            return
        log("Wi-Fi", "on" if on else "off")
        if not on and self.active is not None:
            self.deactivate(R_DEV_USER, R_AC_DEVICE_DISCONNECTED)
        self.nm.update(NM, WirelessEnabled=dbus.Boolean(on))
        self.radio_changed()

    def radio_changed(self):
        if self.wifi_on():
            self.dev.set_state(DEV_DISCONNECTED, 2)
            GLib.timeout_add(800, lambda: (self.show_aps(), self.autoconnect(), False)[-1])
        else:
            if self.active is not None:
                self.deactivate(R_DEV_USER, R_AC_DEVICE_DISCONNECTED)
            self.hide_aps()
            self.dev.set_state(DEV_UNAVAILABLE, 0)

    def autoconnect(self):
        if self.active is not None or self.autoconnect_blocked or not self.wifi_on():
            return
        for p in self.profiles:
            net = self.net(p.ssid) if p.ssid else None
            if p.ctype == "802-11-wireless" and p.mode == "infrastructure" and net is not None:
                log("autoconnecting", repr(p.name))
                self.activate(p)
                return

    # --- connecting -----------------------------------------------------------

    def activate(self, profile):
        if self.active is not None:
            self.deactivate(R_DEV_NEW_ACTIVATION, R_AC_DEVICE_DISCONNECTED, quick=True)
        self.autoconnect_blocked = False
        ac = Active(self, profile, self.dev)
        self.active = ac
        self.nm.update(NM, ActiveConnections=ao([ac.path]))
        self.dev.update(DEVICE, ActiveConnection=dbus.ObjectPath(ac.path))
        ac.set_state(AC_ACTIVATING, 0)
        self.dev.set_state(DEV_PREPARE, 0)
        GLib.timeout_add(DELAY_MS // 3, lambda: (self.dev.set_state(DEV_CONFIG, 0) if self.active is ac else None, False)[-1])
        GLib.timeout_add(DELAY_MS, self.finish, ac)
        log("connecting", repr(profile.name))
        return ac

    def finish(self, ac):
        if ac is not self.active:
            return False
        p = ac.profile
        net = self.net(p.ssid)
        if net is None:
            self.fail(ac, R_DEV_SSID_NOT_FOUND)
        elif net.kind in ("psk", "sae", "mixed") and p.psk != net.password:
            self.fail(ac, R_DEV_NO_SECRETS)
        elif net.kind in ("eap", "wep"):
            self.fail(ac, 9)  # SUPPLICANT_CONFIG_FAILED
        else:
            self.dev.set_state(DEV_IP_CONFIG, 0)
            self.dev.set_state(DEV_ACTIVATED, 0)
            self.dev.update(WIRELESS, ActiveAccessPoint=dbus.ObjectPath(net.aps[0].path))
            ac.update(ACTIVE, Default=dbus.Boolean(True))
            ac.set_state(AC_ACTIVATED, 0)
            log("connected to", repr(p.name))
        return False

    def fail(self, ac, dev_reason):
        log("connect failed, device reason", dev_reason)
        self.active = None
        if REVERSE:
            ac.set_state(AC_DEACTIVATED, R_AC_DEVICE_DISCONNECTED)
            self.dev.set_state(DEV_FAILED, dev_reason)
        else:
            self.dev.set_state(DEV_FAILED, dev_reason)
            ac.set_state(AC_DEACTIVATED, R_AC_DEVICE_DISCONNECTED)
        self.forget_active(ac)
        self.dev.set_state(DEV_DISCONNECTED, dev_reason)

    def deactivate(self, dev_reason, ac_reason, quick=False):
        ac = self.active
        if ac is None:
            return
        self.active = None
        ac.set_state(AC_DEACTIVATING, ac_reason)
        self.dev.set_state(DEV_DEACTIVATING, dev_reason)

        def done():
            ac.set_state(AC_DEACTIVATED, ac_reason)
            self.forget_active(ac)
            if self.active is None:
                self.dev.set_state(DEV_DISCONNECTED if self.wifi_on() else DEV_UNAVAILABLE, dev_reason)
            return False

        if quick:
            done()
        else:
            GLib.timeout_add(400, done)

    def forget_active(self, ac):
        self.dev.update(WIRELESS, ActiveAccessPoint=dbus.ObjectPath("/"))
        if self.active is None:
            self.dev.update(DEVICE, ActiveConnection=dbus.ObjectPath("/"))
            self.nm.update(NM, ActiveConnections=ao([]))
        GLib.timeout_add(100, lambda: (ac.drop() if ac.path in self.objects else None, False)[-1])

    def scan(self):
        self.scanning = True

        def done():
            import random
            for net in self.nets:
                for ap in net.aps:
                    s = int(ap.ifaces[AP_IFACE]["Strength"])
                    ap.update(AP_IFACE, Strength=dbus.Byte(max(1, min(100, s + random.randint(-6, 6)))))
            self.dev.update(WIRELESS, LastScan=dbus.Int64(boottime_ms()))
            self.scanning = False
            log("scanned")
            return False

        GLib.timeout_add(1500, done)

    # --- stdin ----------------------------------------------------------------

    def command(self, words):
        cmd, args = words[0], words[1:]
        if cmd in ("off", "on"):
            self.set_enabled(cmd == "on")
        elif cmd == "rfkill" and args:
            self.nm.update(NM, WirelessHardwareEnabled=dbus.Boolean(args[0] != "on"))
            self.radio_changed()
        elif cmd == "add" and len(args) >= 2 and args[1] in KINDS:
            net = Net(args[0], args[1], [int(args[2]) if len(args) > 2 else 60],
                      args[3] if len(args) > 3 else None)
            self.nets.append(net)
            self.show_aps()
        elif cmd == "remove" and args and self.find_net(args[0]):
            net = self.find_net(args[0])
            self.hide_aps(net)
            self.nets.remove(net)
            if self.active is not None and self.active.profile.ssid == net.ssid:
                self.fail(self.active, R_DEV_SSID_NOT_FOUND)
        elif cmd == "strength" and len(args) == 2 and self.find_net(args[0]):
            for ap in self.find_net(args[0]).aps:
                ap.update(AP_IFACE, Strength=dbus.Byte(int(args[1])))
        elif cmd == "password" and len(args) == 2 and self.find_net(args[0]):
            self.find_net(args[0]).password = args[1]
        elif cmd == "drop" and self.active is not None:
            self.fail(self.active, R_DEV_SUPPLICANT_DISCONNECT)
        elif cmd == "restart":
            log("restarting")
            self.stop()
            GLib.timeout_add(2000, lambda: (self.start(), False)[-1])
        elif cmd == "list":
            for net in self.nets:
                print("  %-24r %-5s %s%s" % (ssid_text(net.ssid), net.kind,
                                             [int(ap.ifaces[AP_IFACE]["Strength"]) for ap in net.aps] or "out of range",
                                             "  password %r" % net.password if net.password else ""))
            for p in self.profiles:
                print("  saved %r (%s)%s" % (p.name, p.key_mgmt or p.ctype,
                                             "  <- active" if self.active and self.active.profile is p else ""))
            sys.stdout.flush()
        elif cmd == "quit":
            loop.quit()
        else:
            print(__doc__.split("Commands on stdin:")[1].split("Environment:")[0], end="")


def start_bus():
    """A private dbus-daemon on an abstract socket: no files, only this user."""
    conf = tempfile.NamedTemporaryFile("w", suffix=".conf", delete=False)
    conf.write("""<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:abstract=rpod-fake-nm-%d</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
""" % os.getpid())
    conf.close()
    daemon = subprocess.Popen(["dbus-daemon", "--nofork", "--print-address=1", "--config-file=" + conf.name],
                              stdout=subprocess.PIPE, text=True)
    address = daemon.stdout.readline().strip()
    os.unlink(conf.name)
    if not address:
        sys.exit("fake-nm: dbus-daemon didn't start")
    return daemon, address


def main():
    global loop
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    daemon = None
    if len(sys.argv) > 1:
        address = sys.argv[1]
    else:
        daemon, address = start_bus()
    bus = dbus.bus.BusConnection(address)
    fake = Fake(bus)
    print("fake-nm: NetworkManager on its own bus. Run the sim with:\n\n    RPOD_WIFI_BUS=%s make sim\n"
          % shlex.quote(address), flush=True)

    loop = GLib.MainLoop()

    pending = [b""]

    def on_stdin(fd, cond):
        # os.read, not readline: several lines can come in one read, and
        # GLib won't call again for what's left in Python's buffer.
        data = os.read(fd, 4096)
        if not data:
            return False  # EOF: keep serving
        pending[0] += data
        *lines, pending[0] = pending[0].split(b"\n")
        for line in lines:
            try:
                words = shlex.split(line.decode("utf-8", "replace"))
                if words:
                    fake.command(words)
            except Exception as e:  # a typo shouldn't take the fake down
                print("fake-nm: %s" % e, flush=True)
        return True

    GLib.io_add_watch(sys.stdin.fileno(), GLib.IO_IN | GLib.IO_HUP, on_stdin)
    try:
        from gi.repository import GLibUnix
        signal_add = GLibUnix.signal_add
    except ImportError:  # PyGObject before 3.52
        signal_add = GLib.unix_signal_add
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal_add(GLib.PRIORITY_DEFAULT, sig, loop.quit)
    try:
        loop.run()
    finally:
        if daemon is not None:
            daemon.terminate()


if __name__ == "__main__":
    main()

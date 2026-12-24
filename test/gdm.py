# Stand-ins for GDM and the fingerprint reader, for gnome.sh. They print every
# service the shell starts. Over D-Bus, the test asks which ones run, and tells
# how the fingerprint service ends (timeout, tries or match) or how often the
# reader is in use. The password is "right". With the argument gdm, nobody is logged in yet.
import os
import sys

from gi.repository import Gio, GLib

FINGERPRINT = 'gdm-fingerprint'
SESSION = '/org/gnome/DisplayManager/Session'
XML = Gio.DBusNodeInfo.new_for_xml('''<node>
<interface name="org.gnome.DisplayManager.Manager">
	<method name="RegisterSession"><arg type="a{sv}" direction="in"/></method>
	<method name="OpenSession"><arg type="s" direction="out"/></method>
	<method name="OpenReauthenticationChannel"><arg type="s" direction="in"/><arg type="s" direction="out"/></method>
	<property name="Version" type="s" access="read"/>
</interface>
<interface name="org.gnome.DisplayManager.UserVerifier">
	<method name="EnableExtensions"><arg type="as" direction="in"/></method>
	<method name="BeginVerification"><arg type="s" direction="in"/></method>
	<method name="BeginVerificationForUser"><arg type="s" direction="in"/><arg type="s" direction="in"/></method>
	<method name="AnswerQuery"><arg type="s" direction="in"/><arg type="s" direction="in"/></method>
	<method name="Cancel"/>
	<signal name="ConversationStarted"><arg type="s"/></signal>
	<signal name="ConversationStopped"><arg type="s"/></signal>
	<signal name="Info"><arg type="s"/><arg type="s"/></signal>
	<signal name="SecretInfoQuery"><arg type="s"/><arg type="s"/></signal>
	<signal name="ServiceUnavailable"><arg type="s"/><arg type="s"/></signal>
	<signal name="VerificationComplete"><arg type="s"/></signal>
</interface>
<interface name="org.gnome.DisplayManager.Greeter">
	<method name="SelectUser"><arg type="s" direction="in"/></method>
	<method name="GetTimedLoginDetails"><arg type="b" direction="out"/><arg type="s" direction="out"/><arg type="i" direction="out"/></method>
</interface>
<interface name="net.reactivated.Fprint.Manager">
	<method name="GetDefaultDevice"><arg type="o" direction="out"/></method>
</interface>
<interface name="net.reactivated.Fprint.Device">
	<property name="name" type="s" access="read"/>
	<property name="scan-type" type="s" access="read"/>
</interface>
<interface name="air4c.Test">
	<method name="Running"><arg type="s" direction="out"/></method>
	<method name="Finger"><arg type="s" direction="in"/></method>
	<method name="Busy"><arg type="i" direction="in"/></method>
</interface>
</node>''')
PROPERTIES = {'Version': '51', 'name': 'Reader', 'scan-type': 'press'}

running = {}  # service: its connection
busy = 0


def emit(service, signal, *args):
    running[service].emit_signal(None, SESSION, 'org.gnome.DisplayManager.UserVerifier', signal,
                                 GLib.Variant(f'({"s" * (len(args) + 1)})', (service, *args)))


def end(service, message):
    emit(service, 'ServiceUnavailable', message)
    emit(service, 'ConversationStopped')
    del running[service]


def begin(connection, service):
    global busy
    running[service] = connection
    emit(service, 'ConversationStarted')
    if service != FINGERPRINT:
        emit(service, 'SecretInfoQuery', 'Password: ')
    elif busy:
        busy -= 1
        end(service, '')
    else:
        emit(service, 'Info', 'Place your finger on the fingerprint reader')


def called(connection, _sender, _path, _interface, method, args, invocation):
    global busy
    args, reply = args.unpack(), None
    match method:
        case 'OpenReauthenticationChannel' if sys.argv[1] == 'gdm':
            invocation.return_dbus_error('org.freedesktop.DBus.Error.AccessDenied', 'No session')
            return
        case 'OpenSession' | 'OpenReauthenticationChannel':
            running.clear()  # the screen was unlocked since
            reply = GLib.Variant('(s)', (server.get_client_address(),))
        case 'GetTimedLoginDetails':
            reply = GLib.Variant('(bsi)', (False, '', 0))
        case 'GetDefaultDevice':
            reply = GLib.Variant('(o)', ('/net/reactivated/Fprint/Device/0',))
        case 'BeginVerification' | 'BeginVerificationForUser':
            print('start', *args, flush=True)
            if args[0] in running:
                print('already running', args[0], flush=True)
            GLib.idle_add(begin, connection, args[0])
        case 'AnswerQuery' if args[1] == 'right':
            emit(args[0], 'VerificationComplete')
            running.clear()
        case 'Cancel':
            running.clear()
        case 'Running':
            reply = GLib.Variant('(s)', (' '.join(sorted(running)),))
        case 'Busy':
            busy = args[0]
        case 'Finger' if args[0] == 'match':
            emit(FINGERPRINT, 'VerificationComplete')
            running.clear()
        case 'Finger':
            end(FINGERPRINT, 'Too many tries' if args[0] == 'tries' else '')
    invocation.return_value(reply)


def export(connection, path, *names):
    for name in names:
        connection.register_object(path, XML.lookup_interface(name), called,
                                   lambda *args: GLib.Variant('s', PROPERTIES[args[4]]), None)


def connected(_server, connection):
    connections.append(connection)
    export(connection, SESSION, 'org.gnome.DisplayManager.UserVerifier', 'org.gnome.DisplayManager.Greeter')
    return True


os.umask(0)
connections = []
server = Gio.DBusServer.new_sync('unix:tmpdir=/tmp', Gio.DBusServerFlags.NONE, Gio.dbus_generate_guid(), None, None)
server.connect('new-connection', connected)
server.start()

bus = Gio.bus_get_sync(Gio.BusType.SYSTEM)
export(bus, '/org/gnome/DisplayManager/Manager', 'org.gnome.DisplayManager.Manager', 'air4c.Test')
export(bus, '/net/reactivated/Fprint/Manager', 'net.reactivated.Fprint.Manager')
export(bus, '/net/reactivated/Fprint/Device/0', 'net.reactivated.Fprint.Device')
for name in 'net.reactivated.Fprint', 'org.gnome.DisplayManager':
    Gio.bus_own_name_on_connection(bus, name, Gio.BusNameOwnerFlags.NONE, None, None)
GLib.MainLoop().run()

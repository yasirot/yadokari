# win32-rail の試し: GTK 4 の入力欄を 1 つ出す (入力欄にフォーカスが来ると、GTK は Wayland の text-input-v3 を
# 有効にする)。tests/win32rail-check.ps1 が、Weston が IME を付けたことをログで見る
#   GDK_BACKEND=wayland python3 gtkentry.py [秒]
import sys
import gi

gi.require_version('Gtk', '4.0')
from gi.repository import GLib, Gtk

secs = int(sys.argv[1]) if len(sys.argv) > 1 else 10


def activate(app):
    win = Gtk.ApplicationWindow(application=app, title='gtkentry')
    entry = Gtk.Entry()
    win.set_child(entry)
    win.present()
    entry.grab_focus()
    GLib.timeout_add_seconds(secs, app.quit)


app = Gtk.Application(application_id='jp.yadokari.gtkentry')
app.connect('activate', activate)
app.run([])

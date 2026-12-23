# Installer tests: install, update, uninstall, all in test mode (AGENT_BROKER_SETUP_TEST): the programs go to a scratch
# folder, PATH and Start with Windows to test keys under HKCU\Software\AgentResourceBroker, and every broker runs on a
# private pipe. Nothing of the owner's install, PATH or broker is touched.
#
#   python tests/integration/setup_test.py

import ctypes
import json
import os
import shutil
import subprocess
import sys
import time
import winreg
from ctypes import wintypes

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
BIN = os.path.join(ROOT, "build", "Release")
# The characters a user name can hold that a shell would read: the scratch path carries them all.
SCRATCH = os.path.join(ROOT, "build", "test", "setup a&b (c)^d%%e%%i! %s-%d" % (time.strftime("%H%M%S"), os.getpid()))
FOLDER = os.path.join(SCRATCH, "Programs", "AgentResourceBroker")
SETTINGS = os.path.join(SCRATCH, "Settings")
ENV_KEY = r"Software\AgentResourceBroker\TestEnvironment"
RUN_KEY = r"Software\AgentResourceBroker\TestRun"
RUN_ONCE_KEY = r"Software\AgentResourceBroker\TestRunOnce"
PIPE = "AgentBrokerSetupTest-%d" % os.getpid()
OTHER_PATH = r"C:\Tools;%USERPROFILE%\bin"

passed, failed = 0, []
STARTED = []	# brokers this test started, ended on the way out whatever happens


def check(what, ok, detail=""):
	global passed
	if ok:
		passed += 1
		print("  ok    " + what)
	else:
		failed.append(what)
		print("  FAIL  " + what + (("\n        | " + detail) if detail else ""))


def env(pipe=True):
	e = dict(os.environ)
	e["AGENT_BROKER_SETUP_TEST"] = SCRATCH
	if pipe:
		e["AGENT_BROKER_PIPE"] = PIPE
	else:
		e.pop("AGENT_BROKER_PIPE", None)
	return e


def broker(exe, *args, pipe=True):
	result = subprocess.run([exe, *args], env=env(pipe), capture_output=True, text=True, timeout=60)
	return result.returncode, result.stdout.strip()


def read(key, name):
	try:
		with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key) as k:
			return winreg.QueryValueEx(k, name)
	except FileNotFoundError:
		return None, None


def write(key, name, value, kind):
	with winreg.CreateKey(winreg.HKEY_CURRENT_USER, key) as k:
		winreg.SetValueEx(k, name, 0, kind, value)


def drop_keys():
	for key in (ENV_KEY, RUN_KEY, RUN_ONCE_KEY):
		try:
			winreg.DeleteKey(winreg.HKEY_CURRENT_USER, key)
		except FileNotFoundError:
			pass


KERNEL32 = ctypes.WinDLL("kernel32", use_last_error=True)
KERNEL32.CreateFileW.restype = wintypes.HANDLE


def pipe_up():
	return KERNEL32.WaitNamedPipeW("\\\\.\\pipe\\" + PIPE, 0) != 0 or ctypes.get_last_error() != 2	# 2: no such pipe


def wait_for(condition, seconds):
	end = time.time() + seconds
	while time.time() < end:
		if condition():
			return True
		time.sleep(0.25)
	return condition()


def start_installed_broker(*extra):
	# The installed copy, as Start with Windows runs it: hidden in the tray, with its window (to be asked to exit).
	process = subprocess.Popen([os.path.join(FOLDER, "AgentResourceBroker.exe"), "--hidden", "--state", os.path.join(SETTINGS, "state.json"),
		"--config", os.path.join(SETTINGS, "config.json"), *extra], env=env(), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	wait_for(pipe_up, 10)	# not for its window: an install right after a broker starts must still reach it
	STARTED.append(process)
	return process


def set_created(folder, when):
	# A folder's creation time, as the broker's sweep reads it (Windows FILETIME: 100 ns since 1601).
	handle = KERNEL32.CreateFileW(folder, 0x100, 0x7, None, 3, 0x02000000, None)	# FILE_WRITE_ATTRIBUTES, share all, OPEN_EXISTING, BACKUP_SEMANTICS
	ticks = int((when + 11644473600) * 10000000)
	stamp = wintypes.FILETIME(ticks & 0xFFFFFFFF, ticks >> 32)
	KERNEL32.SetFileTime(wintypes.HANDLE(handle), ctypes.byref(stamp), None, None)
	KERNEL32.CloseHandle(wintypes.HANDLE(handle))


def exited(process, seconds=15):
	try:
		process.wait(seconds)
		return True
	except subprocess.TimeoutExpired:
		return False


def path_entries():
	value, _ = read(ENV_KEY, "Path")
	return [p for p in (value or "").split(";") if p]


def same_bytes(a, b):
	with open(a, "rb") as x, open(b, "rb") as y:
		return x.read() == y.read()


def leftovers():
	return [f for f in os.listdir(FOLDER) if ".old-" in f or f.endswith(".new")] if os.path.isdir(FOLDER) else []


class FakeGitHub:
	# The latest-release reply and the release's files, as GitHub serves them. SHA256SUMS.txt is written the way the
	# release job's sha256sum (Git Bash) writes it: "<hash> *<name>".
	def __init__(self, folder):
		import http.server, threading
		self.folder, self.tag, self.sums, self.assets = folder, "v99.0.0", None, ("AgentResourceBroker.exe", "AgentLease.exe", "SHA256SUMS.txt")
		fake = self
		class Handler(http.server.BaseHTTPRequestHandler):
			def log_message(self, *args):
				pass
			def do_GET(self):
				base = "http://127.0.0.1:%d" % fake.server.server_port
				if self.path == "/latest":
					assets = [{"name": n, "browser_download_url": base + "/files/" + n} for n in fake.assets]
					body = json.dumps({"tag_name": fake.tag, "html_url": base + "/page", "assets": assets}).encode()
				elif self.path.startswith("/files/"):
					name = self.path[len("/files/"):]
					if name == "SHA256SUMS.txt":
						body = (fake.sums if fake.sums is not None else
							"".join("%s *%s\n" % (sha256(os.path.join(fake.folder, n)), n) for n in ("AgentResourceBroker.exe", "AgentLease.exe"))).encode()
					else:
						body = open(os.path.join(fake.folder, name), "rb").read()
				else:
					self.send_response(404)
					self.end_headers()
					return
				self.send_response(200)
				self.send_header("Content-Length", str(len(body)))
				self.end_headers()
				self.wfile.write(body)
		self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
		threading.Thread(target=self.server.serve_forever, daemon=True).start()
		self.url = "http://127.0.0.1:%d/latest" % self.server.server_port


def sha256(path):
	import hashlib
	return hashlib.sha256(open(path, "rb").read()).hexdigest()


def update_folders():
	return [n for n in os.listdir(SCRATCH) if n.startswith("AgentResourceBroker-update-")]


def updates(build_broker, installed):
	release = os.path.join(SCRATCH, "Release")
	os.makedirs(release)
	shutil.copyfile(build_broker, os.path.join(release, "AgentResourceBroker.exe"))
	shutil.copyfile(os.path.join(BIN, "AgentLease.exe"), os.path.join(release, "AgentLease.exe"))
	temp_before = set(os.listdir(os.environ["TEMP"]))
	github = FakeGitHub(release)
	os.environ["AGENT_BROKER_UPDATE_URL"] = github.url
	run_command = '"%s" --hidden' % installed
	try:
		code, out = broker(build_broker, "--check-update")
		check("a newer release is seen", code == 0 and "latest 99.0.0" in out and "newer available" in out, out)
		code, out = broker(build_broker, "--update-now")
		check("--update-now refuses when nothing is installed", code == 1 and "not installed" in out and not os.path.exists(FOLDER), out)

		broker(build_broker, "--install", "--startup")
		with open(installed, "ab") as f:	# the installed broker is the "old" one
			f.write(b"old")
		old = open(installed, "rb").read()

		github.sums = "0" * 64 + " *AgentResourceBroker.exe\n" + "0" * 64 + " *AgentLease.exe\n"
		code, out = broker(build_broker, "--update-now")
		check("a download that doesn't match its release is refused", code == 1 and "didn't match" in out, out)
		github.sums = "%s *AgentResourceBroker.exe\n" % sha256(os.path.join(release, "AgentResourceBroker.exe"))
		code, out = broker(build_broker, "--update-now")
		check("sums that leave a program out are refused", code == 1 and "didn't match" in out, out)
		github.sums, github.assets = None, ("AgentResourceBroker.exe", "AgentLease.exe")
		code, out = broker(build_broker, "--update-now")
		check("a release without its sums is refused", code == 1 and "can't be installed from here" in out, out)
		github.assets = ("AgentResourceBroker.exe", "AgentLease.exe", "SHA256SUMS.txt")
		check("none of those touched the install", open(installed, "rb").read() == old)
		check("nor left a download behind", update_folders() == [], str(update_folders()))

		running = start_installed_broker()
		code, out = broker(build_broker, "--update-now")	# from a copy that isn't installed, without --startup
		check("a matching download starts the new installer", code == 0 and out.endswith("updating"), out)
		check("the running broker is asked to exit", exited(running, 30))
		check("the new programs are installed", wait_for(lambda: same_bytes(installed, build_broker), 30))
		check("Start with Windows stays on", wait_for(lambda: read(RUN_KEY, "AgentResourceBroker")[0] == run_command, 10), str(read(RUN_KEY, "AgentResourceBroker")))

		github.tag = "v0.0.0"
		code, out = broker(build_broker, "--check-update")
		check("an older or equal release isn't offered", code == 0 and "newer available" not in out, out)
		github.tag = "v99.0.0-beta"
		code, out = broker(build_broker, "--check-update")
		check("a release without a plain version isn't offered", code == 1, out)
	finally:
		os.environ.pop("AGENT_BROKER_UPDATE_URL", None)
		github.server.shutdown()
	new_in_temp = [n for n in set(os.listdir(os.environ["TEMP"])) - temp_before if n.startswith("AgentResourceBroker-")]
	check("the tests download into their scratch folder, never %TEMP%", new_in_temp == [], str(new_in_temp))
	broker(build_broker, "--uninstall", "--remove-settings")
	wait_for(lambda: not os.path.exists(FOLDER), 20)


def main():
	drop_keys()
	os.makedirs(SETTINGS)
	build_broker = os.path.join(BIN, "AgentResourceBroker.exe")
	installed = os.path.join(FOLDER, "AgentResourceBroker.exe")
	run_command = '"%s" --hidden' % installed
	write(ENV_KEY, "Path", OTHER_PATH, winreg.REG_EXPAND_SZ)

	print("fresh install")
	code, out = broker(build_broker, "--install", "--startup")
	check("install succeeds", code == 0 and out == "installed", out)
	check("both programs copied", all(os.path.isfile(os.path.join(FOLDER, p)) for p in ("AgentResourceBroker.exe", "AgentLease.exe")))
	check("PATH gets the folder once, others kept", path_entries() == OTHER_PATH.split(";") + [FOLDER], str(path_entries()))
	check("PATH keeps its type", read(ENV_KEY, "Path")[1] == winreg.REG_EXPAND_SZ)
	check("Start with Windows set to the installed copy", read(RUN_KEY, "AgentResourceBroker")[0] == run_command, str(read(RUN_KEY, "AgentResourceBroker")))
	check("nothing staged left behind", leftovers() == [], str(leftovers()))

	print("install again: without a flag it keeps Start with Windows, --no-startup turns it off")
	code, out = broker(build_broker, "--install")
	check("kept", code == 0 and read(RUN_KEY, "AgentResourceBroker")[0] == run_command, out)
	code, out = broker(build_broker, "--install", "--no-startup")
	check("succeeds", code == 0, out)
	check("PATH still has the folder once", path_entries().count(FOLDER) == 1, str(path_entries()))
	check("Start with Windows cleared", read(RUN_KEY, "AgentResourceBroker")[0] is None)

	print("update over a running broker and an AgentLease in use")
	running = start_installed_broker()
	check("installed broker runs", pipe_up())
	lease = os.path.join(FOLDER, "AgentLease.exe")
	# An agent's AgentLease that runs through the update (FakeLoad under its name: a real running program, which can
	# be renamed but not overwritten or deleted, and differs from the new AgentLease).
	shutil.copyfile(os.path.join(BIN, "FakeLoad.exe"), lease)
	in_use = subprocess.Popen([lease, "--seconds", "60"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	STARTED.append(in_use)
	time.sleep(0.5)
	check("AgentLease running", in_use.poll() is None)
	code, out = broker(build_broker, "--install", "--startup")
	check("update succeeds", code == 0 and out == "installed", out)
	check("the running broker was asked to exit", exited(running) and not pipe_up())
	check("AgentLease is the new one", same_bytes(lease, os.path.join(BIN, "AgentLease.exe")))
	check("the broker is the new one", same_bytes(installed, build_broker))
	check("the running AgentLease was set aside", any(".old-" in f for f in leftovers()), str(leftovers()))
	check("and keeps running", in_use.poll() is None)
	in_use.terminate()
	in_use.wait(10)
	code, out = broker(build_broker, "--install", "--startup")
	check("the next install clears what was set aside", code == 0 and leftovers() == [], out + str(leftovers()))

	print("--install on the installed copy itself")
	running = start_installed_broker()
	code, out = broker(installed, "--install", "--startup")
	check("succeeds", code == 0, out)
	check("its running broker is left alone", pipe_up() and running.poll() is None)
	running.terminate()
	running.wait(10)

	print("a test install never reaches the owner's broker")
	code, out = broker(build_broker, "--install", pipe=False)
	check("refused without a private pipe", code == 1 and "didn't exit" in out, out)

	print("uninstall refused while a broker that can't be asked runs")
	headless = subprocess.Popen([build_broker, "--no-dialog", "--state", os.path.join(SCRATCH, "s2.json"), "--config", os.path.join(SCRATCH, "c2.json")],
		env=env(), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	STARTED.append(headless)
	wait_for(pipe_up, 10)
	code, out = broker(build_broker, "--uninstall")
	check("refused", code == 1 and "nothing was removed" in out, out)
	check("PATH unchanged", FOLDER in path_entries())
	check("programs kept", os.path.isfile(installed))
	headless.terminate()
	headless.wait(10)
	wait_for(lambda: not pipe_up(), 10)

	print("uninstall, keeping settings, while the installed broker runs")
	for name in ("config.json", "state.json"):
		open(os.path.join(SETTINGS, name), "w").write("{}")
	running = start_installed_broker()
	code, out = broker(build_broker, "--uninstall")
	check("succeeds", code == 0 and out == "uninstalled", out)
	check("the running broker exited", exited(running))
	check("program folder removed", wait_for(lambda: not os.path.exists(FOLDER), 20))
	check("PATH back to the others", path_entries() == OTHER_PATH.split(";"), str(path_entries()))
	check("Start with Windows removed", read(RUN_KEY, "AgentResourceBroker")[0] is None)
	check("settings kept", all(os.path.isfile(os.path.join(SETTINGS, n)) for n in ("config.json", "state.json")))

	print("uninstall --remove-settings deletes only the settings files")
	broker(build_broker, "--install")
	notes = os.path.join(SETTINGS, "notes.txt")
	open(notes, "w").write("mine")
	code, out = broker(build_broker, "--uninstall", "--remove-settings", "--config", os.path.join(SCRATCH, "elsewhere", "config.json"))
	check("succeeds", code == 0, out)
	check("program folder removed", wait_for(lambda: not os.path.exists(FOLDER), 20))
	check("settings files deleted", wait_for(lambda: not any(os.path.exists(os.path.join(SETTINGS, n)) for n in ("config.json", "state.json")), 10))
	check("another file in the folder kept, and so the folder", os.path.isfile(notes))
	os.makedirs(os.path.join(SCRATCH, "elsewhere"), exist_ok=True)
	check("--config's folder never touched", os.path.isdir(os.path.join(SCRATCH, "elsewhere")))
	os.remove(notes)
	open(os.path.join(SETTINGS, "config.json"), "w").write("{}")
	broker(build_broker, "--install")
	broker(build_broker, "--uninstall", "--remove-settings")
	check("an emptied settings folder goes too", wait_for(lambda: not os.path.exists(SETTINGS), 20))

	print("uninstall leaves a portable copy's Start with Windows entry")
	broker(build_broker, "--install")
	portable = '"%s" --hidden' % build_broker
	write(RUN_KEY, "AgentResourceBroker", portable, winreg.REG_SZ)
	code, out = broker(build_broker, "--uninstall")
	check("succeeds", code == 0, out)
	check("the portable copy's entry is kept", read(RUN_KEY, "AgentResourceBroker")[0] == portable)
	wait_for(lambda: not os.path.exists(FOLDER), 20)


	print("a downloaded copy with another name installs itself, not a neighbour")
	source = os.path.join(SCRATCH, "Downloads")
	os.makedirs(source)
	renamed = os.path.join(source, "AgentResourceBroker (1).exe")
	shutil.copyfile(build_broker, renamed)
	shutil.copyfile(os.path.join(BIN, "AgentLease.exe"), os.path.join(source, "AgentLease.exe"))
	shutil.copyfile(os.path.join(BIN, "FakeLoad.exe"), os.path.join(source, "AgentResourceBroker.exe"))	# an older neighbour
	code, out = broker(renamed, "--install")
	check("succeeds", code == 0, out)
	check("the broker installed is the one that ran", same_bytes(installed, build_broker))

	print("a swap that fails puts the old programs back")
	with open(installed, "ab") as f:
		f.write(b"old")
	old_broker = open(installed, "rb").read()
	lease = os.path.join(FOLDER, "AgentLease.exe")
	with open(lease, "rb") as locked:	# open without delete sharing: it can't be renamed aside
		code, out = broker(build_broker, "--install")
		check("refused", code == 1 and "old ones are kept" in out, out)
		check("the old broker is back", open(installed, "rb").read() == old_broker)
		check("nothing staged or set aside is left", leftovers() == [], str(leftovers()))
	code, out = broker(build_broker, "--install")
	check("the next install works", code == 0 and same_bytes(installed, build_broker), out)

	print("uninstall while an agent's AgentLease runs, and a broker started in its own folder")
	shutil.copyfile(os.path.join(BIN, "FakeLoad.exe"), lease)
	in_use = subprocess.Popen([lease, "--seconds", "60"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	STARTED.append(in_use)
	open(os.path.join(SETTINGS, "config.json"), "w").write("{}")	# before the broker starts: it writes this file too
	inside = subprocess.Popen([installed, "--hidden", "--state", os.path.join(SETTINGS, "state.json"), "--config", os.path.join(SETTINGS, "config.json")],
		cwd=FOLDER, env=env(), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	STARTED.append(inside)
	wait_for(pipe_up, 10)
	code, out = broker(build_broker, "--uninstall", "--remove-settings")
	check("succeeds, and says the AgentLease goes later", code == 0 and "still running" in out, out)
	check("the broker exited", exited(inside))
	check("settings deleted without waiting for the agent", wait_for(lambda: not os.path.exists(os.path.join(SETTINGS, "config.json")), 15))
	check("the broker's own file removed", wait_for(lambda: not os.path.exists(installed), 15))
	check("the AgentLease in use still there", os.path.exists(lease))
	in_use.terminate()
	in_use.wait(10)
	check("and removed once it ends, with the folder", wait_for(lambda: not os.path.exists(FOLDER), 15))
	check("nothing left for the next sign-in", read(RUN_ONCE_KEY, "AgentResourceBroker.Uninstall")[0] is None)

	print("a failed update in a test run puts no box on the screen")
	lonely = os.path.join(SCRATCH, "Lonely")
	os.makedirs(lonely)
	shutil.copyfile(build_broker, os.path.join(lonely, "AgentResourceBroker.exe"))	# no AgentLease beside it
	started = time.time()
	try:
		result = subprocess.run([os.path.join(lonely, "AgentResourceBroker.exe"), "--install", "--update"], env=env(), capture_output=True, text=True, timeout=15)
		check("it fails and exits at once (a box would wait for a click)", result.returncode == 1 and time.time() - started < 10, result.stdout)
	except subprocess.TimeoutExpired:
		check("it fails and exits at once (a box would wait for a click)", False, "still waiting after 15 s: a box is open")

	print("a reinstall while an uninstall helper still waits on an AgentLease survives it")
	broker(build_broker, "--install")
	lease = os.path.join(FOLDER, "AgentLease.exe")
	shutil.copyfile(os.path.join(BIN, "FakeLoad.exe"), lease)
	held = subprocess.Popen([lease, "--seconds", "60"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	STARTED.append(held)
	code, out = broker(build_broker, "--uninstall")
	check("uninstall leaves the AgentLease in use to its helper", code == 0 and "still running" in out, out)
	wait_for(lambda: not os.path.exists(installed), 15)
	code, out = broker(build_broker, "--install")
	check("the reinstall works", code == 0, out)
	time.sleep(6)	# the helper retries every 2 s
	check("the helper left the new install alone", os.path.isfile(installed) and same_bytes(lease, os.path.join(BIN, "AgentLease.exe")))
	held.terminate()
	held.wait(10)
	time.sleep(5)
	check("also once the old AgentLease ends", os.path.isfile(installed) and os.path.isfile(lease))

	print("a helper that can't wait on the broker touches nothing")
	for name in ("config.json", "state.json"):
		open(os.path.join(SETTINGS, name), "w").write("{}")
	code, out = broker(build_broker, "--finish-uninstall", "123456", "--remove-settings")
	check("it refuses", code == 1, out)
	check("settings kept", all(os.path.isfile(os.path.join(SETTINGS, n)) for n in ("config.json", "state.json")))
	check("programs kept", os.path.isfile(installed) and os.path.isfile(lease))

	print("updating over a 1.0 broker stops it (1.0 knows no exit message)")
	v10 = os.environ.get("AGENT_BROKER_V10")	# a 1.0 AgentResourceBroker.exe (commit 2ab4964); see the README
	if not v10:
		print("  skip  AGENT_BROKER_V10 isn't set")
	else:
		legacy_pipe = "AgentBrokerLegacyTest-%d" % os.getpid()
		legacy_env = dict(env())
		legacy_env["AGENT_BROKER_PIPE"] = legacy_pipe
		old = subprocess.Popen([v10, "--hidden", "--state", os.path.join(SCRATCH, "s10.json"), "--config", os.path.join(SCRATCH, "c10.json")],
			env=legacy_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
		STARTED.append(old)
		time.sleep(2)
		check("the 1.0 broker runs", old.poll() is None)
		os.environ["AGENT_BROKER_LEGACY_PIPE"] = legacy_pipe
		try:
			started = time.time()
			code, out = broker(build_broker, "--install")
		finally:
			os.environ.pop("AGENT_BROKER_LEGACY_PIPE", None)
		check("the install succeeds", code == 0, out)
		check("the 1.0 broker exited", exited(old, 5))
		check("without the 20 s wait", time.time() - started < 10)

	print("a sign-in pass removes only the install it was named for")
	code, out = broker(build_broker, "--finish-uninstall", "0", "--install-id", "1-1")	# an install that's gone
	check("another install is left alone", code == 0 and os.path.isfile(installed) and os.path.isfile(lease), out)
	this_id = open(os.path.join(FOLDER, "install.id")).read()
	code, out = broker(build_broker, "--finish-uninstall", "0", "--install-id", this_id)
	check("its own install is removed", code == 0 and wait_for(lambda: not os.path.exists(FOLDER), 10), out)
	broker(build_broker, "--install")

	print("a starting broker keeps the helper a pending uninstall needs at sign-in")
	pending = os.path.join(SCRATCH, "AgentResourceBroker-uninstall-3-3")
	os.makedirs(pending)
	open(os.path.join(pending, "AgentResourceBroker.exe"), "wb").write(b"x")
	set_created(pending, time.time() - 2 * 3600)
	write(RUN_ONCE_KEY, "AgentResourceBroker.Uninstall", '"%s" --finish-uninstall 0 --install-id none' % os.path.join(pending, "AgentResourceBroker.exe"), winreg.REG_SZ)
	running = start_installed_broker()
	time.sleep(3)
	check("kept", os.path.isfile(os.path.join(pending, "AgentResourceBroker.exe")))
	running.terminate()
	running.wait(10)
	write(RUN_ONCE_KEY, "AgentResourceBroker.Uninstall", "", winreg.REG_SZ)
	winreg.DeleteValue(winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN_ONCE_KEY, 0, winreg.KEY_SET_VALUE), "AgentResourceBroker.Uninstall")
	shutil.rmtree(pending, ignore_errors=True)

	print("an install that fails keeps an uninstall left for the next sign-in")
	write(RUN_ONCE_KEY, "AgentResourceBroker.Uninstall", '"x.exe" --finish-uninstall 0', winreg.REG_SZ)
	headless = subprocess.Popen([build_broker, "--no-dialog", "--state", os.path.join(SCRATCH, "s3.json"), "--config", os.path.join(SCRATCH, "c3.json")],
		env=env(), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	STARTED.append(headless)
	wait_for(pipe_up, 10)
	code, out = broker(build_broker, "--install")	# a broker that can't be asked to exit: the install fails
	check("the install fails", code == 1 and "didn't exit" in out, out)
	check("the pending uninstall is kept", read(RUN_ONCE_KEY, "AgentResourceBroker.Uninstall")[0] is not None)
	headless.terminate()
	headless.wait(10)
	wait_for(lambda: not pipe_up(), 10)

	print("an install cancels an uninstall left for the next sign-in")
	write(RUN_ONCE_KEY, "AgentResourceBroker.Uninstall", '"x.exe" --finish-uninstall 0', winreg.REG_SZ)
	code, out = broker(build_broker, "--install")
	check("cleared", code == 0 and read(RUN_ONCE_KEY, "AgentResourceBroker.Uninstall")[0] is None, out)

	print("a starting broker sweeps old leftovers, never a download in progress")
	fresh = os.path.join(SCRATCH, "AgentResourceBroker-update-1.0.0-1-1")
	old = os.path.join(SCRATCH, "AgentResourceBroker-uninstall-2-2")
	for folder in (fresh, old):
		os.makedirs(folder)
		open(os.path.join(folder, "AgentResourceBroker.exe"), "wb").write(b"x")
	set_created(old, time.time() - 2 * 3600)
	running = start_installed_broker()
	check("the old one is removed", wait_for(lambda: not os.path.exists(old), 10))
	check("the fresh one is kept", os.path.isfile(os.path.join(fresh, "AgentResourceBroker.exe")))
	running.terminate()
	running.wait(10)
	shutil.rmtree(fresh, ignore_errors=True)
	broker(build_broker, "--uninstall")
	wait_for(lambda: not os.path.exists(FOLDER), 20)

	print("updates from GitHub (a fake one)")
	updates(build_broker, installed)

	drop_keys()
	shutil.rmtree(SCRATCH, ignore_errors=True)
	print("\n%d passed, %d failed" % (passed, len(failed)))
	for f in failed:
		print("  FAIL  " + f)
	return 1 if failed else 0


if __name__ == "__main__":
	try:
		sys.exit(main())
	finally:
		for process in STARTED:
			if process.poll() is None:
				process.terminate()
		drop_keys()

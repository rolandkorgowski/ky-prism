// The connection to an SSH server, with the system's own sshfs and
// sftp-server and a script in the place of ssh: no network, no login.
#include "document.h"
#include "file_ops_core.h"
#include "jpeg_file.h"
#include "raster_source.h"
#include "sftp_link.h"
#include <QBuffer>
#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QImage>
#include <QTemporaryDir>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vips/vips8>
namespace {
int failures = 0;
void check(bool ok, const char *what) {
  if (!ok) {
    ++failures;
    std::printf("FAIL: %s\n", what);
    std::fflush(stdout);
  }
}
// The longest time the event loop was away: what the window would freeze for.
qint64 away = 0;
bool until(const std::function<bool()> &done, int ms = 8000) {
  QElapsedTimer clock, lap;
  clock.start();
  while (!done() && clock.elapsed() < ms) {
    lap.start();
    QCoreApplication::processEvents();
    away = std::max(away, lap.elapsed());
    ::usleep(2000);
  }
  return done();
}
void write(const QString &path, const QByteArray &bytes) {
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
    std::abort();
}
QByteArray read(const QString &path) {
  QFile file(path);
  return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("?");
}
int entries(const char *folder) { // of /proc/self/fd, /proc/self/task
  return int(QDir(folder).entryList(QDir::AllEntries | QDir::System |
                                    QDir::NoDotAndDotDot)
                 .size());
}

void addresses() {
  const auto as = [](const char *text) {
    const auto place = SftpPlace::parse(QString::fromUtf8(text));
    return place ? QString("%1|%2|%3|%4").arg(place->user, place->host)
                       .arg(place->port)
                       .arg(place->folder)
                 : QString("-");
  };
  const auto is = [&](const char *text, const char *expected) {
    const auto got = as(text);
    if (got != QString::fromUtf8(expected)) {
      std::printf("%s -> %s\n", text, got.toUtf8().constData());
      check(false, "address");
    }
  };
  is("serwer", "|serwer|0|");
  is(" jan@nas.dom ", "jan|nas.dom|0|");
  is("jan@nas:2222", "jan|nas|2222|");
  is("jan@nas:Zdjęcia/2026/", "jan|nas|0|Zdjęcia/2026");
  is("jan@nas:/srv//foto", "jan|nas|0|/srv/foto");
  is("jan@nas:~/a b", "jan|nas|0|a b");
  is("jan@firma.pl@nas:x@y", "jan@firma.pl|nas|0|x@y");
  is("sftp://jan@nas:2222/srv/a%20b", "jan|nas|2222|/srv/a b");
  is("SFTP://nas", "|nas|0|");
  is("jan@[fe80::1%eth0]:/x", "jan|fe80::1%eth0|0|/x");
  is("sftp://[::1]:22/", "|::1|22|/");
  // An option instead of a host or a user, and what a shell would run.
  for (const char *bad :
       {"", "@nas", "-oProxyCommand=id", "jan@-oProxyCommand=id",
        "[-oProxyCommand=id]:/", "-l@nas", "nas;id", "nas id", "$(id)@nas",
        "jan:haslo@nas", "sftp://jan:haslo@nas/", "nas:0", "nas:65536",
        "nas/x", "nas:../x", "nas:..", "a\nb", "nas:a\nb"})
    is(bad, "-");
  auto place = *SftpPlace::parse("jan@nas:2222");
  check(place.name() == "jan@nas:2222~" && place.source() == "jan@nas:" &&
            place.address() == "jan@nas:2222",
        "the home folder");
  place.folder = "/srv/foto";
  check(place.name() == "jan@nas:2222" && place.source() == "jan@nas:/" &&
            place.below() == "srv/foto",
        "the whole server");
  place.host = "::1";
  check(place.source() == "jan@[::1]:/" &&
            SftpPlace::parse(place.address())->host == "::1",
        "a numeric address");
  check(SftpTools::rootCommand(place).contains("-p 2222 jan@[::1]:/ '" +
                                               SftpPlaces::root()),
        "the command for root");
  check(!SftpTools::installCommand().isEmpty(), "a command to install");
}
void savedServers() {
  const auto a = *SftpPlace::parse("jan@nas:foto"),
             b = *SftpPlace::parse("ola@nas:/srv");
  check(SftpPlaces::read().isEmpty(), "no servers at first");
  SftpPlaces::remember(a);
  SftpPlaces::remember(b);
  SftpPlaces::remember(a);
  check(SftpPlaces::read() == QList<SftpPlace>({a, b}), "newest first, once");
  check(!read(SftpPlaces::filename()).contains("haslo") &&
            !(QFile::permissions(SftpPlaces::filename()) &
              (QFile::ReadGroup | QFile::ReadOther)),
        "the list is private");
  const QString root = SftpPlaces::root();
  check(SftpPlaces::placeOf(root + "/ola@nas/srv/2026")->folder ==
                "/srv/2026" &&
            SftpPlaces::placeOf(root + "/jan@nas~/x/y")->folder == "x/y" &&
            SftpPlaces::placeOf(root + "/ola@nas")->folder == "/",
        "a saved path leads back to its server");
  check(!SftpPlaces::placeOf(root + "/obcy@nas/x") &&
            !SftpPlaces::placeOf("/home/x") && !SftpPlaces::placeOf(root) &&
            SftpPlaces::connectionOf(root + "/ola@nas/srv") ==
                root + "/ola@nas",
        "other paths do not");
  SftpPlaces::forget(b);
  check(SftpPlaces::read() == QList<SftpPlace>({a}), "forgotten");
  for (int i = 0; i < 40; ++i)
    SftpPlaces::remember(*SftpPlace::parse(QString("s%1").arg(i)));
  check(SftpPlaces::read().size() == 32, "the list has an end");
  write(SftpPlaces::filename(), "[{\"host\":\"-x\"}]");
  SftpPlaces::remember(a);
  check(SftpPlaces::read().isEmpty() &&
            read(SftpPlaces::filename()) == "[{\"host\":\"-x\"}]",
        "a file that is no such list is left alone");
}
void messages() {
  const auto says = [](const char *text, const char *part) {
    check(SftpLink::explain(text).contains(QString::fromUtf8(part)), text);
  };
  says("jan@nas: Permission denied (publickey,password).", "odrzucił");
  says("ssh: Could not resolve hostname nas: Name or service", "nazwie");
  says("ssh: connect to host nas port 22: Connection refused", "porcie");
  says("ssh: connect to host nas port 22: No route to host", "nie odpowiada");
  says("@ WARNING: REMOTE HOST IDENTIFICATION HAS CHANGED! @\n"
       "Host key verification failed.",
       "innym kluczem");
  says("Host key verification failed.", "potwierdzony");
  says("subsystem request failed on channel 0", "SFTP");
  says("fuse: device not found, try 'modprobe fuse' first", "FUSE");
  says("cokolwiek", "Nie udało się");
}

struct Bench {
  QString base, server, script, pidFile, log;
  int number = 0;
  QString path, text, detail;
  QList<AskPass::Question> questions;
  std::optional<QByteArray> reply;
  SftpLink::Setup setup() const {
    SftpLink::Setup s;
    s.askPass = QCoreApplication::applicationFilePath();
    s.ssh = script;
    s.retryMs = {50, 100, 200};
    return s;
  }
  void listen(SftpLink &link) {
    path.clear();
    text.clear();
    detail.clear();
    questions.clear();
    link.opened = [this](const QString &p) { path = p; };
    link.failed = [this](const QString &t, const QString &d) {
      text = t.isEmpty() ? "(refused)" : t;
      detail = d;
    };
    link.asked = [this, &link](const AskPass::Question &question) {
      questions.append(question);
      if (question.kind != AskPass::Question::Notice)
        link.answer(reply);
    };
  }
  // The script is the server afterwards: the same process.
  pid_t pid() const { return pid_t(read(pidFile).trimmed().toInt()); }
  int logins() const { return int(read(log).count("x\n")); }
  void mode(const char *name) const {
    qputenv("PRISM_TEST_SSH", name);
    QFile::remove(log);
    QFile::remove(pidFile);
  }
};
bool isMounted(const QString &folder) {
  return read("/proc/self/mountinfo")
      .contains(" " + QFile::encodeName(folder) + " ");
}
bool alive(pid_t pid) { return pid > 0 && !::kill(pid, 0); }

void connecting(Bench &b) {
  b.mode("open");
  SftpLink link(b.setup());
  b.listen(link);
  const auto place = *SftpPlace::parse("jan@nas:" + b.server);
  link.open(place);
  check(link.state() == SftpLink::State::Connecting, "connecting");
  check(until([&] { return !b.path.isEmpty(); }) &&
            b.path == SftpPlaces::root() + "/jan@nas" + b.server &&
            link.state() == SftpLink::State::On,
        "connected, the folder is open");
  const QString here = b.path;
  check(QDir(here).entryList(QDir::Files).size() == 5, "the files are listed");
  check(read(here + "/a.jpg") == read(b.server + "/a.jpg") &&
            QFileInfo(here + "/a.jpg").isReadable(),
        "a file is the same");
  check(QFileInfo(here + "/dowiazanie.jpg").size() ==
                QFileInfo(b.server + "/a.jpg").size() &&
            !QFileInfo(here + "/dowiazanie.jpg").isSymLink(),
        "a link shows what it leads to on the server");
  // Nothing on the server can be changed.
  QFile touched(here + "/a.jpg"), added(here + "/nowy.jpg");
  check(!touched.open(QIODevice::ReadWrite) &&
            !added.open(QIODevice::WriteOnly) && !QFile::remove(here + "/a.jpg") &&
            !QDir().rmdir(here + "/pusty") && !QFile::moveToTrash(here + "/a.jpg") &&
            QFile::exists(b.server + "/a.jpg") &&
            QDir(b.server).entryList(QDir::Files).size() == 5,
        "the server is for reading only");
  // The ways a photo is read.
  const auto token = std::make_shared<std::atomic_bool>(false);
  check(JpegFile::read(here + "/a.jpg", token, 4, 1 << 30) ==
            read(b.server + "/a.jpg"),
        "a whole JPEG");
  try {
    const auto sum = [&](const QString &file) {
      RasterSource source(file, token);
      return vips::VImage::new_from_source(
                 vips::VSource(source.get(), vips::NOSTEAL), "",
                 vips::VImage::option()->set("access", VIPS_ACCESS_SEQUENTIAL))
          .avg();
    };
    check(sum(here + "/a.jpg") == sum(b.server + "/a.jpg") &&
              sum(here + "/b.tif") == sum(b.server + "/b.tif"),
          "photos are decoded from the server");
  } catch (const std::exception &e) {
    std::printf("%s\n", e.what());
    check(false, "photos are decoded from the server");
  }
  { // Copying from the server to the own disk, and never the other way.
    const QString mine = b.base + "/moje";
    QDir().mkpath(mine);
    const auto stop = std::make_shared<std::atomic_bool>(false);
    const auto items = FileOps::examineCopy(
        {here + "/a.jpg", here + "/zażółć gęślą.jpg"}, mine, stop);
    const auto report = FileOps::copyItems(items, false, stop);
    check(items.size() == 2 && report.copied == 2 &&
              read(mine + "/a.jpg") == read(b.server + "/a.jpg") &&
              read(mine + "/zażółć gęślą.jpg") == "x",
          "photos are copied from the server");
    bool written = false;
    try {
      const auto back = FileOps::copyItems(
          FileOps::examineCopy({b.server + "/a.jpg"}, here + "/pusty", stop),
          false, stop);
      written = back.copied > 0;
    } catch (const std::exception &) {
    }
    check(!written && QDir(b.server + "/pusty").isEmpty(),
          "nothing is copied to the server");
  }
  // Another folder of the same server: no second login.
  b.path.clear();
  auto other = place;
  other.folder += "/duzo";
  link.open(other);
  check(until([&] { return !b.path.isEmpty(); }) && b.logins() == 1,
        "another folder on the same connection");
  int count = 0;
  for (QDirIterator it(b.path, QDir::Files); it.hasNext(); it.next())
    ++count;
  check(count == 20000, "a folder with 20 000 files");
  other.folder = "/nie/ma/takiego";
  link.open(other);
  check(until([&] { return !b.text.isEmpty(); }) &&
            b.text.contains("nie ma takiego folderu") &&
            link.state() == SftpLink::State::On,
        "no such folder; the connection stays");
  const auto pid = b.pid();
  check(alive(pid), "the server runs");
  link.close();
  check(link.state() == SftpLink::State::Off && !isMounted(link.folder()) &&
            !QFileInfo::exists(link.folder()) && until([&] { return !alive(pid); }),
        "nothing is left after disconnecting");
}
void questions(Bench &b) {
  const auto place = *SftpPlace::parse("jan@nas:" + b.server);
  std::unique_ptr<SftpLink> link;
  const auto run = [&](const char *mode, std::optional<QByteArray> reply) {
    link.reset();
    b.mode(mode);
    b.reply = std::move(reply);
    link = std::make_unique<SftpLink>(b.setup());
    b.listen(*link);
    link->open(place);
    until([&] { return !b.path.isEmpty() || !b.text.isEmpty(); });
  };
  run("password", QByteArray("tajne hasło; $(id) 'x'"));
  check(!b.path.isEmpty() && b.questions.size() == 1 &&
            b.questions.first().kind == AskPass::Question::Secret &&
            b.questions.first().text == "jan@nas's password:",
        "a password opens the server");
  // Lost: a password is never asked for again by itself.
  ::kill(b.pid(), SIGKILL);
  check(until([&] { return link->state() == SftpLink::State::Lost; }) &&
            !until([&] { return b.logins() > 1; }, 400) &&
            b.questions.size() == 1,
        "no login without the user after a password");
  b.path.clear();
  link->open(place);
  check(until([&] { return !b.path.isEmpty(); }) && b.questions.size() == 2,
        "opened again with the password");
  run("password", QByteArray("zle"));
  check(b.text.contains("odrzucił logowanie") &&
            b.detail.contains("Permission denied") &&
            link->state() == SftpLink::State::Off && !isMounted(link->folder()),
        "a wrong password");
  run("password", {});
  check(b.text == "(refused)" && b.questions.size() == 1 && b.logins() == 1 &&
            read(b.log).count("haslo") == 0,
        "no password given: ssh is not left to try an empty one");
  run("server", QByteArray("yes"));
  check(!b.path.isEmpty() &&
            b.questions.first().kind == AskPass::Question::Server &&
            b.questions.first().text.contains("SHA256:"),
        "a new server is confirmed");
  run("server", {});
  check(b.text == "(refused)", "a new server is refused");
  run("touch", {});
  check(!b.path.isEmpty() &&
            b.questions.first().kind == AskPass::Question::Notice,
        "a key that waits for a touch");
}
void silence(Bench &b) {
  const auto place = *SftpPlace::parse("jan@nas:" + b.server);
  b.mode("open");
  auto setup = b.setup();
  setup.probeMs = 100;
  setup.slowMs = 200;
  setup.deadMs = 60000;
  auto link = std::make_unique<SftpLink>(setup);
  b.listen(*link);
  link->open(place);
  check(until([&] { return !b.path.isEmpty(); }), "connected");
  const QString here = b.path;
  ::kill(b.pid(), SIGSTOP);
  std::atomic_int waiting{0}, back{0};
  std::vector<std::thread> threads;
  const auto also = [&](std::function<void()> work) {
    threads.emplace_back([&, work = std::move(work)] {
      ++waiting;
      work();
      ++back;
    });
  };
  also([&] { read(here + "/b.tif"); });
  also([&] { QDir(here + "/duzo").entryList(); });
  also([&] { QFileInfo::exists(here + "/nowe pytanie"); });
  away = 0;
  check(until([&] { return link->slow(); }) && waiting == 3 && back == 0,
        "a server that does not answer is noticed");
  check(away < 100, "the event loop is never held up by it");
  // It answers again: nothing was lost.
  ::kill(b.pid(), SIGCONT);
  check(until([&] { return !link->slow() && back == 3; }) &&
            link->state() == SftpLink::State::On && b.logins() == 1,
        "the server answers again");
  // Silent once more, and the user has enough.
  ::kill(b.pid(), SIGSTOP);
  also([&] { read(here + "/c.bin"); });
  also([&] { QFileInfo::exists(here + "/drugie pytanie"); });
  check(until([&] { return link->slow(); }), "silent again");
  QElapsedTimer clock;
  clock.start();
  link->close();
  check(until([&] { return back == 5; }, 2000) && clock.elapsed() < 1500,
        "disconnecting ends every wait at once");
  check(!isMounted(link->folder()) && until([&] { return !alive(b.pid()); }),
        "and leaves nothing");
  for (auto &thread : threads)
    thread.join();
  threads.clear();
  // Nobody at the computer: given up and connected again by itself.
  back = waiting = 0;
  setup.deadMs = 300;
  link = std::make_unique<SftpLink>(setup);
  b.listen(*link);
  b.mode("open");
  link->open(place);
  check(until([&] { return !b.path.isEmpty(); }), "connected once more");
  const auto old = b.pid();
  ::kill(old, SIGSTOP);
  also([&] { read(here + "/b.tif"); });
  check(until([&] { return link->state() == SftpLink::State::Again; }) &&
            until([&] { return link->state() == SftpLink::State::On; }) &&
            b.logins() == 2 && back == 1 && !alive(old),
        "a dead connection is replaced");
  check(read(here + "/a.jpg") == read(b.server + "/a.jpg"),
        "the same path works again");
  // The server is gone for good.
  qputenv("PRISM_TEST_SSH", "gone");
  ::kill(b.pid(), SIGKILL);
  check(until([&] { return link->state() == SftpLink::State::Lost; }) &&
            b.logins() == 5,
        "after three more attempts the user is told");
  for (auto &thread : threads)
    thread.join();
}
void givingUp(Bench &b) {
  const auto place = *SftpPlace::parse("jan@nas:" + b.server);
  b.mode("hang");
  auto link = std::make_unique<SftpLink>(b.setup());
  b.listen(*link);
  link->open(place);
  check(until([&] { return b.pid() > 0; }), "ssh waits for the server");
  QElapsedTimer clock;
  clock.start();
  link->close();
  check(clock.elapsed() < 1000 && until([&] { return !alive(b.pid()); }) &&
            b.text.isEmpty() && !isMounted(link->folder()),
        "connecting is cancelled at once");
  auto setup = b.setup();
  setup.connectMs = 300;
  link = std::make_unique<SftpLink>(setup);
  b.listen(*link);
  link->open(place);
  check(until([&] { return !b.text.isEmpty(); }, 3000) &&
            b.text.contains("nie odpowiada"),
        "connecting has an end");
  setup = b.setup();
  setup.tools.sshfs = "/nie/ma/sshfs";
  link = std::make_unique<SftpLink>(setup);
  b.listen(*link);
  link->open(place);
  check(until([&] { return !b.text.isEmpty(); }) &&
            link->state() == SftpLink::State::Off,
        "sshfs is gone");
}
void otherPrograms(Bench &b, const SftpTools &tools) {
  const auto place = *SftpPlace::parse("jan@nas:" + b.server);
  const QString folder = SftpPlaces::root() + "/" + place.name();
  const auto start = [&](QProcess &p) {
    b.mode("open");
    QDir().mkpath(folder);
    p.start(tools.sshfs, {"-f", place.source(), folder, "-o",
                          "ro,ssh_command=" + b.script});
    return until([&] { return isMounted(folder); });
  };
  { // Another window is connected: its connection is used and left alone.
    QProcess theirs;
    check(start(theirs), "a connection of another window");
    SftpLink link(b.setup());
    b.listen(link);
    link.open(place);
    check(until([&] { return !b.path.isEmpty(); }) && b.logins() == 1,
          "is used");
    link.close();
    check(isMounted(folder) && QFile::exists(b.path + "/a.jpg"),
          "and stays when this one disconnects");
    // Theirs waits for a silent server: not ours to end.
    ::kill(b.pid(), SIGSTOP);
    b.listen(link);
    link.open(place);
    check(until([&] { return !b.text.isEmpty(); }) &&
              b.text.contains("inne okno") && isMounted(folder) &&
              link.state() == SftpLink::State::Off,
          "a connection that does not answer is left to its window");
    ::kill(b.pid(), SIGCONT);
    check(until([&] { return QFile::exists(folder + "/tmp"); }) ||
              isMounted(folder),
          "and goes on");
    theirs.kill();
    theirs.waitForFinished();
  }
  { // It was killed: the folder answers with an error until it is replaced.
    check(isMounted(folder), "a dead connection was left");
    SftpLink link(b.setup());
    b.listen(link);
    link.open(place);
    check(until([&] { return !b.path.isEmpty(); }) &&
              QFile::exists(b.path + "/a.jpg"),
          "a dead connection is replaced by a new one");
  }
  check(!isMounted(folder), "nothing is left of either");
}
void leaks(Bench &b) {
  const auto place = *SftpPlace::parse("jan@nas:" + b.server);
  b.reply = QByteArray("tajne hasło; $(id) 'x'");
  int files = 0, threads = 0;
  for (int i = 0; i < 12; ++i) {
    {
      b.mode("password");
      SftpLink link(b.setup());
      b.listen(link);
      link.open(place);
      if (i % 3) // every third one is cancelled on its way
        until([&] { return !b.path.isEmpty(); });
      if (i % 3 == 2)
        QDir(b.path).entryList();
    }
    until([] { return false; }, 5); // deferred deletions
    if (i == 3) {
      files = entries("/proc/self/fd");
      threads = entries("/proc/self/task");
    }
  }
  check(entries("/proc/self/fd") == files &&
            entries("/proc/self/task") <= threads,
        "no file, socket or thread is left after many connections");
  check(QDir(SftpPlaces::root())
            .entryList(QDir::AllEntries | QDir::Hidden | QDir::System |
                       QDir::NoDotAndDotDot)
            .isEmpty(),
        "no folder or socket either");
}
} // namespace

// Whatever happened, no folder of this test stays mounted.
struct Unmount {
  QString base;
  ~Unmount() {
    const auto all = read("/proc/self/mountinfo").split('\n');
    for (const auto &line : all) {
      const auto fields = line.split(' ');
      if (fields.size() > 4 && fields.at(4).startsWith(QFile::encodeName(base)))
        QProcess::execute(SftpTools::find().unmount,
                          {"-uzq", "--", QFile::decodeName(fields.at(4))});
    }
  }
};

// Without an argument: what needs no server. --mount: the real connections;
// they need FUSE and depend on time, so an installation does not wait for them.
int main(int argc, char **argv) {
  const int answered = AskPass::answerSsh(argc, argv);
  if (answered >= 0)
    return answered;
  std::signal(SIGPIPE, SIG_IGN);
  if (VIPS_INIT(argv[0]))
    return 1;
  QCoreApplication app(argc, argv);
  QTemporaryDir temporary;
  const QString base = QFileInfo(temporary.path()).canonicalFilePath();
  qputenv("PRISM_SFTP_DIR", (base + "/polaczenia").toUtf8());
  qputenv("XDG_DATA_HOME", (base + "/dane").toUtf8());
  const bool mounting = app.arguments().contains("--mount");
  if (!mounting) {
    addresses();
    savedServers();
    messages();
  }
  const auto finish = [&](const char *skipped) {
    if (failures)
      return 1;
    if (skipped)
      std::printf("SKIP: %s\n", skipped);
    else
      std::puts("sftp: all checks passed");
    return skipped ? 77 : 0;
  };
  if (!mounting || !QFile::exists("/proc/self/mountinfo"))
    return finish(mounting ? "no list of mounted folders here" : nullptr);
  const Unmount atTheEnd{base};
  const auto tools = SftpTools::find();
  QString daemon;
  for (const char *at :
       {"/usr/lib/openssh/sftp-server", "/usr/lib/ssh/sftp-server",
        "/usr/libexec/openssh/sftp-server", "/usr/libexec/sftp-server"})
    if (daemon.isEmpty() && QFileInfo(at).isExecutable())
      daemon = at;
  if (!tools.ready() || tools.rootOnly || daemon.isEmpty())
    return finish("no sshfs or sftp-server here");

  Bench b;
  b.base = base;
  b.server = base + "/serwer";
  b.script = base + "/ssh";
  b.pidFile = base + "/pid";
  b.log = base + "/logowania";
  QDir().mkpath(b.server + "/duzo");
  QDir().mkpath(b.server + "/pusty");
  QImage picture(1600, 1200, QImage::Format_RGB888);
  for (int y = 0; y < picture.height(); ++y)
    for (int x = 0; x < picture.width() * 3; ++x)
      picture.scanLine(y)[x] = uchar((x * 7 + y * 13) ^ (x * y >> 6));
  picture.save(b.server + "/a.jpg", "JPEG", 95);
  try {
    vips::VImage::new_from_memory_copy(picture.constBits(),
                                       size_t(picture.sizeInBytes()), 1600,
                                       1200, 3, VIPS_FORMAT_UCHAR)
        .tiffsave((b.server + "/b.tif").toUtf8().constData());
  } catch (const std::exception &) {
    return finish("no TIFF here");
  }
  write(b.server + "/c.bin", QByteArray(6 << 20, 'c'));
  write(b.server + "/zażółć gęślą.jpg", "x");
  QFile::link(b.server + "/a.jpg", b.server + "/dowiazanie.jpg");
  for (int i = 0; i < 20000; ++i)
    ::close(::open((b.server + QString("/duzo/IMG_%1.jpg").arg(i))
                       .toUtf8()
                       .constData(),
                   O_WRONLY | O_CREAT, 0600));
  write(b.script, "#!/bin/sh\n"
                  "echo x >> '" + b.log.toUtf8() + "'\n"
                  "serve() { echo $$ > '" + b.pidFile.toUtf8() + "'; exec " +
                      daemon.toUtf8() + "; }\n"
                  "case \"$PRISM_TEST_SSH\" in\n"
                  "hang) echo $$ > '" + b.pidFile.toUtf8() + "'; exec sleep 300 ;;\n"
                  "gone) echo 'ssh: connect to host nas port 22: No route to host' >&2; exit 255 ;;\n"
                  // As ssh does it: a refusal is an empty password.
                  "password) for i in 1 2 3; do\n"
                  "    a=$(\"$SSH_ASKPASS\" \"jan@nas's password: \")\n"
                  "    echo \"haslo\" >> '" + b.log.toUtf8() + "'\n"
                  "    [ \"$a\" = \"tajne hasło; \\$(id) 'x'\" ] && serve\n"
                  "    echo 'Permission denied, please try again.' >&2\n"
                  "  done\n"
                  "  echo 'jan@nas: Permission denied (publickey,password).' >&2; exit 255 ;;\n"
                  "server) a=$(\"$SSH_ASKPASS\" \"The authenticity of host 'nas' can't be established.\n"
                  "ED25519 key fingerprint is SHA256:abc.\n"
                  "Are you sure you want to continue connecting (yes/no/[fingerprint])? \")\n"
                  "  [ \"$a\" = yes ] && serve\n"
                  "  echo 'Host key verification failed.' >&2; exit 255 ;;\n"
                  "touch) SSH_ASKPASS_PROMPT=none \"$SSH_ASKPASS\" 'Confirm user presence' & \n"
                  "  sleep 0.3; kill $!; serve ;;\n"
                  "esac\nserve\n");
  ::chmod(b.script.toUtf8().constData(), 0700);
  { // Whether this system lets a user mount at all (containers often do not).
    b.mode("open");
    const QString there = base + "/proba";
    QDir().mkpath(there);
    QProcess trial;
    trial.start(tools.sshfs, {"-f", "nas:/", there, "-o",
                              "ro,ssh_command=" + b.script});
    if (!until([&] { return isMounted(there); }, 5000))
      return finish("no mounting for users here");
    trial.terminate();
    trial.waitForFinished(3000);
    QProcess::execute(tools.unmount, {"-uzq", there});
  }
  const std::pair<const char *, std::function<void()>> parts[] = {
      {"connecting", [&] { connecting(b); }},
      {"questions", [&] { questions(b); }},
      {"silence", [&] { silence(b); }},
      {"giving up", [&] { givingUp(b); }},
      {"other programs", [&] { otherPrograms(b, tools); }},
      {"leaks", [&] { leaks(b); }}};
  for (const auto &[name, run] : parts) {
    QElapsedTimer clock;
    clock.start();
    run();
    std::printf("%-15s %5lld ms\n", name, static_cast<long long>(clock.elapsed()));
    std::fflush(stdout);
  }
  return finish(nullptr);
}

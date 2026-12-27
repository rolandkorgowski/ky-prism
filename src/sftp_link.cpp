#include "sftp_link.h"
#include "path_probe.h"
#include <QDir>
#include <QFile>
#include <QProcessEnvironment>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
namespace {
// Runs in the child between fork and exec: async-signal-safe calls only.
void ownGroup() {
  ::setpgid(0, 0);
#ifdef __linux__
  // The program crashed or was killed: sshfs unmounts and ends too.
  ::prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
}
bool device(const QByteArray &path, dev_t &out) {
  struct stat st{};
  if (::stat(path.constData(), &st))
    return false;
  out = st.st_dev;
  return true;
}
// A name that is new each time is asked of the server itself, not of a cache.
QByteArray freshName(const QString &folder) {
  static quint64 number = 0;
  return QFile::encodeName(folder + QString("/.ky-prism-%1-%2")
                                        .arg(::getpid())
                                        .arg(++number));
}
} // namespace

SftpLink::SftpLink(Setup given) : setup(std::move(given)) {
  process.setStandardInputFile(QProcess::nullDevice());
  process.setStandardOutputFile(QProcess::nullDevice());
  process.setChildProcessModifier(ownGroup);
  QObject::connect(&process, &QProcess::readyReadStandardError, this, [this] {
    // A long greeting of the server must not push out the reason.
    messages = (messages + QString::fromLocal8Bit(process.readAllStandardError()))
                   .right(4000);
  });
  QObject::connect(&process, &QProcess::finished, this, [this] { ended(); });
  QObject::connect(&process, &QProcess::errorOccurred, this,
                   [this](QProcess::ProcessError error) {
                     if (error == QProcess::FailedToStart)
                       ended();
                   });
  questions.asked = [this](const AskPass::Question &question) {
    if (question.kind == AskPass::Question::Secret)
      secret = true;
    // Later, on a connection made again, nobody expects a question. ssh would
    // send an empty password and ask twice more; the server counts each one.
    if (now != State::Connecting) {
      if (question.kind != AskPass::Question::Notice) {
        secret = true;
        questions.answer({});
        kill();
      }
      return;
    }
    questionOpen = true;
    patience.stop();
    if (asked)
      asked(question);
    else
      answer({});
  };
  questions.gone = [this] {
    questionOpen = false;
    if (now == State::Connecting)
      patience.start();
    if (questionGone)
      questionGone();
  };
  mounted.answered = [this](const QString &, bool there) {
    if (!there || (now != State::Connecting && now != State::Again))
      return;
    patience.stop();
    retries = 0;
    probeClock.start();
    pulse.start();
    const bool first = now == State::Connecting;
    set(State::On);
    if (first)
      look();
  };
  looking.answered = [this](const QString &path, bool there) {
    if (now != State::On)
      return;
    if (there) {
      if (opened)
        opened(path);
    } else if (failed)
      failed("Na serwerze nie ma takiego folderu albo nie masz do niego "
             "dostępu. Połączenie działa — popraw folder i spróbuj ponownie.",
             wanted.folder);
  };
  probe.answered = [this](const QString &, bool) {
    probeClock.restart();
    if (silent) {
      silent = false;
      if (changed)
        changed();
    }
  };
  patience.setSingleShot(true);
  patience.setInterval(setup.connectMs);
  QObject::connect(&patience, &QTimer::timeout, this, [this] {
    messages = "timed out";
    kill();
  });
  pulse.setInterval(std::clamp(setup.probeMs / 5, 20, 2000));
  QObject::connect(&pulse, &QTimer::timeout, this, [this] { beat(); });
  retry.setSingleShot(true);
  QObject::connect(&retry, &QTimer::timeout, this, [this] { start(); });
}
SftpLink::~SftpLink() {
  asked = {};
  questionGone = {};
  opened = {};
  failed = {};
  changed = {};
  close();
}
void SftpLink::set(State state) {
  if (now == state)
    return;
  now = state;
  if (changed)
    changed();
}
void SftpLink::open(const SftpPlace &place) {
  if (!place.valid())
    return;
  const QString folder = SftpPlaces::root() + "/" + place.name();
  // Of a connection made elsewhere nothing is known: it is examined again.
  if (now == State::On && folder == mountPoint && !shared) {
    wanted = place;
    look();
    return;
  }
  close();
  wanted = place;
  mountPoint = folder;
  secret = refused = false;
  retries = 0;
  set(State::Connecting);
  start();
}
void SftpLink::answer(std::optional<QByteArray> text) {
  if (!questionOpen)
    return;
  questionOpen = false;
  if (!text) {
    // Ended here: ssh takes a refusal for an empty password, sends it and
    // asks again, twice.
    refused = true;
    questions.answer({});
    kill();
    return;
  }
  questions.answer(std::move(text));
  if (now == State::Connecting)
    patience.start();
}
void SftpLink::start() {
  const QString root = SftpPlaces::root();
  const auto rootName = QFile::encodeName(root);
  // Only this user may look inside: the socket of the questions is there.
  struct stat st{};
  if (!QDir().mkpath(root) || ::lstat(rootName.constData(), &st) ||
      !S_ISDIR(st.st_mode) || st.st_uid != ::getuid() ||
      ::chmod(rootName.constData(), S_IRWXU)) {
    giveUp("Nie można utworzyć lokalnego folderu połączenia.", root);
    return;
  }
  // A connection left by a program that crashed, or made by another window.
  enum { Unknown, Free, Alive, Broken };
  auto found = std::make_shared<std::atomic_int>(Unknown);
  const auto here = QFile::encodeName(mountPoint);
  PathProbe::ask(
      [found, here, rootName, asked = freshName(mountPoint)] {
        dev_t mine = 0, parent = 0;
        const bool top = device(rootName, parent);
        if (!device(here, mine))
          found->store(errno == ENOENT ? Free : Broken);
        else if (top && mine == parent)
          found->store(Free);
        else {
          // The folder itself may still be answered from a cache.
          struct stat other{};
          const bool answers = !::lstat(asked.constData(), &other) ||
                               errno == ENOENT || errno == EACCES;
          found->store(answers ? Alive : Broken);
        }
        return true;
      },
      400);
  shared = found->load() == Alive;
  if (shared) {
    set(State::On);
    look();
    return;
  }
  if (found->load() == Unknown) {
    // Perhaps another window waits there for a slow server: left alone.
    if (now == State::Again)
      ended();
    else
      giveUp("Lokalny folder tego połączenia nie odpowiada. Może używać go "
             "inne okno programu. Spróbuj ponownie za chwilę.",
             mountPoint);
    return;
  }
  if (found->load() != Free)
    unmount();
  started = true;
  if (::mkdir(here.constData(), S_IRWXU) && errno != EEXIST) {
    giveUp("Nie można utworzyć lokalnego folderu połączenia.", mountPoint);
    return;
  }
  if (setup.tools.rootOnly) {
    // The folder stays: the command of root needs it.
    now = State::Off;
    if (failed)
      failed("W tym systemie serwer może podłączyć tylko root. Wykonaj to "
             "polecenie w terminalu, a potem wybierz ponownie „Połącz”:",
             SftpTools::rootCommand(wanted));
    return;
  }
  if (!setup.askPass.isEmpty() && questions.path().isEmpty())
    questions.listen(root + QString("/.pytanie-%1-%2")
                                .arg(::getpid())
                                .arg(quintptr(this) & 0xffffff, 0, 16));
  auto environment = QProcessEnvironment::systemEnvironment();
  environment.insert("LC_ALL", "C"); // explain() reads the messages
  environment.remove("SSH_ASKPASS");
  if (!questions.path().isEmpty()) {
    environment.insert("SSH_ASKPASS", setup.askPass);
    environment.insert("KY_PRISM_ASKPASS", questions.path());
  }
  // Never a question in the terminal the program was started from.
  environment.insert("SSH_ASKPASS_REQUIRE", "force");
  process.setProcessEnvironment(environment);
  // auto_cache: a photo opened again is not fetched again. The attributes of
  // a listed folder are kept: without them each file is one more question.
  // Links are followed on the server, so they show what is there.
  QStringList arguments{
      "-f", wanted.source(), mountPoint, "-o",
      // dcache_dir_timeout: see ServerFiles::rememberedMs
      "ro,auto_cache,follow_symlinks,dcache_max_size=200000,"
      "dcache_stat_timeout=120,dcache_dir_timeout=2",
      // A network that went away is noticed within 15 to 20 seconds.
      "-o", "ServerAliveInterval=5", "-o", "ServerAliveCountMax=3", "-o",
      "ConnectTimeout=10"};
  if (wanted.port)
    arguments << "-p" << QString::number(wanted.port);
  if (!setup.ssh.isEmpty())
    arguments << "-o"
              << "ssh_command=" + setup.ssh;
  messages.clear();
  patience.start();
  mounted.ask(mountPoint, [rootName](const QString &path,
                                     const std::atomic_bool &stopped) {
    const auto name = QFile::encodeName(path);
    dev_t mine, parent;
    if (!device(rootName, parent))
      return false;
    // The first answer from below comes when the server is connected.
    while (!stopped.load()) {
      if (device(name, mine) && mine != parent)
        return true;
      ::usleep(50 * 1000);
    }
    return false;
  });
  // Last: when it cannot start, ended() is called from here.
  process.start(setup.tools.sshfs, arguments, QIODevice::ReadOnly);
}
void SftpLink::look() {
  const QString below = wanted.below();
  looking.ask(below.isEmpty() ? mountPoint : mountPoint + "/" + below,
              [](const QString &path, const std::atomic_bool &) {
                struct stat st{};
                return !::stat(QFile::encodeName(path).constData(), &st) &&
                       S_ISDIR(st.st_mode);
              });
}
void SftpLink::beat() {
  if (now != State::On || shared)
    return;
  const auto waited = probeClock.elapsed();
  if (probe.asking()) {
    if (waited >= setup.probeMs + setup.deadMs) {
      messages = "timed out";
      kill();
    } else if (waited >= setup.probeMs + setup.slowMs && !silent) {
      silent = true;
      if (changed)
        changed();
    }
    return;
  }
  if (waited < setup.probeMs)
    return;
  probe.ask(QFile::decodeName(freshName(mountPoint)),
            [](const QString &path, const std::atomic_bool &) {
              struct stat st{};
              return !::lstat(QFile::encodeName(path).constData(), &st);
            });
}
void SftpLink::kill() {
  const auto pid = process.processId();
  if (pid > 0)
    ::kill(pid_t(-pid), SIGKILL); // ssh is in the same group
  if (process.state() != QProcess::NotRunning)
    process.kill();
}
void SftpLink::unmount() {
  if (mountPoint.isEmpty() || setup.tools.unmount.isEmpty())
    return;
  QProcess end;
  end.setStandardInputFile(QProcess::nullDevice());
  end.setStandardOutputFile(QProcess::nullDevice());
  end.setStandardErrorFile(QProcess::nullDevice());
#ifdef __linux__
  end.start(setup.tools.unmount, {"-u", "-z", "--", mountPoint});
#else
  end.start(setup.tools.unmount, {"-f", mountPoint});
#endif
  if (!end.waitForFinished(1500)) {
    end.kill();
    end.waitForFinished(200);
  }
}
void SftpLink::ended() {
  if (now == State::Off)
    return;
  patience.stop();
  pulse.stop();
  mounted.cancel();
  probe.cancel();
  silent = false;
  if (questionOpen) {
    questionOpen = false;
    questions.answer({});
    if (questionGone)
      questionGone();
  }
  messages = (messages + QString::fromLocal8Bit(process.readAllStandardError()))
                 .right(4000);
  // Killed, it leaves a folder that answers every question with an error.
  unmount();
  if (now == State::Connecting) {
    if (refused)
      giveUp({});
    else
      giveUp(explain(messages), messages.trimmed());
    return;
  }
  // A login the server refuses now is not tried again either.
  if (!secret && retries < setup.retryMs.size() &&
      !messages.contains("Permission denied")) {
    retry.start(setup.retryMs.at(retries++));
    set(State::Again);
    return;
  }
  questions.close();
  set(State::Lost);
}
void SftpLink::giveUp(const QString &text, const QString &detail) {
  close();
  if (failed)
    failed(text, detail);
}
void SftpLink::close() {
  // A folder that did not answer at the start is not ours either.
  const bool ours = !shared && now != State::Off && started;
  now = State::Off;
  patience.stop();
  pulse.stop();
  retry.stop();
  mounted.cancel();
  looking.cancel();
  probe.cancel();
  silent = false;
  questionOpen = false;
  questions.close();
  if (process.state() != QProcess::NotRunning) {
    kill();
    process.waitForFinished(1000);
  }
  if (ours) {
    unmount();
    // Only an empty folder goes; never what is in it.
    ::rmdir(QFile::encodeName(mountPoint).constData());
  }
  shared = started = false;
}
QString SftpLink::explain(const QString &text) {
  const auto has = [&](const char *part) {
    return text.contains(QLatin1String(part), Qt::CaseInsensitive);
  };
  if (has("IDENTIFICATION HAS CHANGED"))
    return "Serwer przedstawił się innym kluczem niż poprzednio. Mógł zostać "
           "zainstalowany od nowa, ale ktoś mógł też się pod niego podszyć. "
           "Program się nie połączył. Jeśli to Twoja zmiana, usuń stary klucz "
           "poleceniem ssh-keygen -R i nazwą serwera.";
  if (has("Host key verification failed"))
    return "Klucz serwera nie został potwierdzony.";
  if (has("Permission denied") || has("Too many authentication failures"))
    return "Serwer odrzucił logowanie. Sprawdź nazwę użytkownika oraz hasło "
           "lub klucz.";
  if (has("Could not resolve"))
    return "Nie znaleziono serwera o tej nazwie.";
  if (has("Connection refused"))
    return "Serwer nie przyjmuje połączeń SSH na tym porcie.";
  if (has("subsystem request failed"))
    return "Ten serwer nie udostępnia SFTP.";
  if (has("fusermount") || has("fuse:") || has("mount_fusefs") ||
      has("/dev/fuse"))
#ifdef __FreeBSD__
    return "System nie pozwala zamontować folderu. Jako root wykonaj: kldload "
           "fusefs, potem sysctl vfs.usermount=1.";
#else
    return "System nie pozwala zamontować folderu (FUSE).";
#endif
  if (has("timed out") || has("No route to host") || has("unreachable") ||
      has("Connection closed") || has("Connection reset") ||
      has("has disconnected"))
    return "Serwer nie odpowiada. Sprawdź adres, sieć i czy serwer jest "
           "włączony.";
  return "Nie udało się połączyć z serwerem.";
}

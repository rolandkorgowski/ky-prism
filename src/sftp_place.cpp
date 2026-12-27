#include "sftp_place.h"
#include "local_path.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUrl>
#include <algorithm>
#include <sys/stat.h>
#include <unistd.h>
namespace {
bool matches(const QString &text, const char *pattern) {
  return QRegularExpression(
             QRegularExpression::anchoredPattern(QString::fromLatin1(pattern)))
      .match(text)
      .hasMatch();
}
bool numeric(const QString &host) { return host.contains(':'); } // IPv6
QString bracketed(const QString &host) {
  return numeric(host) ? "[" + host + "]" : host;
}
int portOf(const QString &digits) {
  bool ok = false;
  const int port = digits.toInt(&ok);
  return ok && port > 0 && port < 65536 ? port : -1;
}
constexpr qsizetype most = 32;
} // namespace

QString SftpPlace::tidyFolder(const QString &text) {
  QString folder = text.trimmed();
  if (folder == "~")
    return {};
  if (folder.startsWith("~/"))
    folder = folder.mid(2);
  if (folder.isEmpty())
    return {};
  folder = QDir::cleanPath(folder);
  while (folder.startsWith("//"))
    folder.remove(0, 1);
  return folder == "." ? QString() : folder;
}
std::optional<SftpPlace> SftpPlace::parse(const QString &address) {
  QString text = address.trimmed(), path;
  bool url = false;
  for (const char *scheme : {"sftp://", "ssh://"})
    if (!url && text.startsWith(QLatin1String(scheme), Qt::CaseInsensitive)) {
      url = true;
      text = text.mid(qsizetype(qstrlen(scheme)));
      const auto slash = text.indexOf('/');
      if (slash >= 0) {
        path = QUrl::fromPercentEncoding(text.mid(slash).toUtf8());
        text.truncate(slash);
      }
    }
  static const QRegularExpression parts(QRegularExpression::anchoredPattern(
      R"((?:([^:/\[\]]+)@)?(\[[^\]]+\]|[^:/@\[\]]+)(?::(.*))?)"));
  const auto match = parts.match(text);
  if (!match.hasMatch())
    return {};
  SftpPlace place;
  place.user = match.captured(1);
  place.host = match.captured(2);
  if (place.host.startsWith('['))
    place.host = place.host.mid(1, place.host.size() - 2);
  const QString rest = match.captured(3);
  if (url || matches(rest, "[0-9]+")) {
    if (!rest.isEmpty() && (place.port = portOf(rest)) < 0)
      return {};
  } else
    path = rest;
  // "jan:password@server": a password does not belong here.
  if (!url && place.user.isEmpty() && path.contains('@'))
    return {};
  place.folder = tidyFolder(path);
  if (!place.valid())
    return {};
  return place;
}
bool SftpPlace::valid() const {
  const bool goodHost =
      matches(host, "[A-Za-z0-9_][A-Za-z0-9._-]{0,252}") ||
      (numeric(host) &&
       matches(host, "[0-9A-Fa-f:.]{2,45}(%[A-Za-z0-9_.-]{1,32})?"));
  const bool goodUser =
      user.isEmpty() || matches(user, "[A-Za-z0-9_][A-Za-z0-9._+@-]{0,63}");
  return goodHost && goodUser && port >= 0 && port < 65536 &&
         folder.size() <= 4096 && folder == tidyFolder(folder) &&
         folder != ".." && !folder.startsWith("../") &&
         std::none_of(folder.cbegin(), folder.cend(),
                      [](QChar c) { return c.unicode() < 32; });
}
QString SftpPlace::address() const {
  return (user.isEmpty() ? QString() : user + "@") + bracketed(host) +
         (port ? ":" + QString::number(port) : QString());
}
QString SftpPlace::name() const {
  return address() + (wholeServer() ? QString() : QString("~"));
}
QString SftpPlace::source() const {
  return (user.isEmpty() ? QString() : user + "@") + bracketed(host) + ":" +
         (wholeServer() ? "/" : "");
}
QString SftpPlace::below() const {
  return wholeServer() ? folder.mid(1) : folder;
}

namespace SftpPlaces {
QString root() {
  static const QString value = [] {
    const QString given = qEnvironmentVariable("PRISM_SFTP_DIR");
    if (QDir::isAbsolutePath(given))
      return QDir::cleanPath(given);
    const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    struct stat st{};
    if (QDir::isAbsolutePath(runtime) &&
        !::stat(QFile::encodeName(runtime).constData(), &st) &&
        S_ISDIR(st.st_mode) && st.st_uid == ::getuid())
      return QDir::cleanPath(runtime) + "/ky-prism/sftp";
    const QString state = qEnvironmentVariable("XDG_STATE_HOME");
    return (QDir::isAbsolutePath(state) ? QDir::cleanPath(state)
                                        : QDir::homePath() + "/.local/state") +
           "/ky-prism/sftp";
  }();
  return value;
}
bool contains(const QString &path) { return path.startsWith(root() + "/"); }
QString connectionOf(const QString &path) {
  if (!contains(path))
    return {};
  const auto from = root().size() + 1, end = path.indexOf('/', from);
  return end < 0 ? path : path.left(end);
}
QString filename() {
  return QStandardPaths::writableLocation(
             QStandardPaths::GenericDataLocation) +
         "/omarchy-prism/servers.json";
}
namespace {
// Nothing when the file exists and is not such a list: it is not replaced.
std::optional<QList<SftpPlace>> load() {
  QFile file(filename());
  if (!file.exists())
    return QList<SftpPlace>();
  if (file.size() > 256 * 1024 || !file.open(QIODevice::ReadOnly))
    return {};
  const auto doc = QJsonDocument::fromJson(file.readAll());
  if (!doc.isArray() || doc.array().size() > most)
    return {};
  QList<SftpPlace> places;
  for (const auto &value : doc.array()) {
    const auto o = value.toObject();
    const SftpPlace place{o["user"].toString(), o["host"].toString(),
                          o["folder"].toString(), o["port"].toInt()};
    if (!place.valid())
      return {};
    if (!places.contains(place))
      places.append(place);
  }
  return places;
}
void change(const SftpPlace &place, bool add) {
  const QString file = filename();
  if (!place.valid() || !QDir().mkpath(QFileInfo(file).absolutePath()) ||
      QFileInfo(file).isSymLink())
    return;
  QLockFile lock(file + ".lock");
  if (!lock.tryLock(0))
    return;
  auto places = load();
  if (!places)
    return;
  places->removeAll(place);
  if (add) {
    places->prepend(place);
    while (places->size() > most)
      places->removeLast();
  }
  QJsonArray array;
  for (const auto &p : std::as_const(*places))
    array.append(QJsonObject{{"user", p.user},
                             {"host", p.host},
                             {"folder", p.folder},
                             {"port", p.port}});
  QSaveFile output(file);
  output.setDirectWriteFallback(false);
  if (!output.open(QIODevice::WriteOnly))
    return;
  output.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
  output.write(QJsonDocument(array).toJson());
  output.commit();
}
} // namespace
QList<SftpPlace> read() { return load().value_or(QList<SftpPlace>()); }
void remember(const SftpPlace &place) { change(place, true); }
void forget(const SftpPlace &place) { change(place, false); }
std::optional<Remote> remote(const QString &path) {
  const QString connection = connectionOf(path);
  QString name = connection.mid(root().size() + 1);
  const bool home = name.endsWith('~');
  if (home)
    name.chop(1);
  auto server = SftpPlace::parse(name);
  if (connection.isEmpty() || !server || !server->folder.isEmpty())
    return {};
  const QString below = path.mid(connection.size() + 1);
  return Remote{*server, home ? below : "/" + below};
}
std::optional<SftpPlace> placeOf(const QString &path) {
  const QString connection = connectionOf(path);
  if (connection.isEmpty())
    return {};
  for (auto place : read())
    if (root() + "/" + place.name() == connection) {
      const QString below = path.mid(connection.size() + 1);
      place.folder =
          SftpPlace::tidyFolder(place.wholeServer() ? "/" + below : below);
      if (place.valid())
        return place;
    }
  return {};
}
} // namespace SftpPlaces

SftpTools SftpTools::find() {
  SftpTools tools;
  tools.sshfs = QStandardPaths::findExecutable("sshfs");
  tools.ssh = QStandardPaths::findExecutable("ssh");
#ifdef __linux__
  for (const char *name : {"fusermount3", "fusermount"})
    if (tools.unmount.isEmpty())
      tools.unmount = QStandardPaths::findExecutable(QString::fromLatin1(name));
#else
  tools.unmount = QStandardPaths::findExecutable("umount");
  if (tools.unmount.isEmpty())
    tools.unmount = QStandardPaths::findExecutable("umount", {"/sbin"});
#endif
#ifdef __OpenBSD__
  tools.rootOnly = true;
#endif
  return tools;
}
QString SftpTools::installCommand() {
#if defined(__FreeBSD__)
  return "su -m root -c 'pkg install fusefs-sshfs'";
#elif defined(__OpenBSD__)
  return "doas pkg_add sshfs-fuse";
#else
  // The package manager says which family this is; the names differ.
  const auto has = [](const char *name) {
    return !QStandardPaths::findExecutable(QString::fromLatin1(name)).isEmpty();
  };
  if (has("pacman"))
    return "sudo pacman -S --needed sshfs openssh";
  if (has("apt-get"))
    return "sudo apt install sshfs openssh-client";
  if (has("dnf"))
    return "sudo dnf install fuse-sshfs openssh-clients";
  return "sshfs, ssh, fusermount3";
#endif
}
QString SftpTools::rootCommand(const SftpPlace &place) {
  // Host and user need no quotes; the local folder may (its path is ours,
  // but the home folder can have any name).
  QString target = SftpPlaces::root() + "/" + place.name();
  target.replace("'", "'\\''");
  return QString("doas sshfs -o ro,allow_other,follow_symlinks,uid=%1,gid=%2 "
                 "-o ServerAliveInterval=5 -o ServerAliveCountMax=3 "
                 "%3%4 '%5'")
      .arg(::getuid())
      .arg(::getgid())
      .arg(place.port ? QString("-p %1 ").arg(place.port) : QString(),
           place.source(), target);
}

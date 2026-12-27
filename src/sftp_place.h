#pragma once
#include <QList>
#include <QString>
#include <QStringList>
#include <optional>
// A folder on an SSH server, as the user names it. The host and the user are
// arguments of sshfs and ssh, so they come from a narrow set of characters: a
// leading "-" would be an option there (CVE-2026-48711).
struct SftpPlace {
  QString user, host;
  QString folder; // from "/", or from the home folder; empty: the home folder
  int port = 0;   // 0: what ~/.ssh/config says, normally 22

  bool operator==(const SftpPlace &other) const {
    return user == other.user && host == other.host &&
           folder == other.folder && port == other.port;
  }
  // "host", "user@host", "user@host:2222", "user@host:folder" and
  // "sftp://user@host:port/folder". Nothing for any other text.
  static std::optional<SftpPlace> parse(const QString &address);
  static QString tidyFolder(const QString &folder);
  bool valid() const;
  QString address() const; // user@host:port, as parse() reads it
  // The connection: the whole server, or the home folder when `folder` is not
  // given from "/". Its name is the name of the local folder.
  bool wholeServer() const { return folder.startsWith('/'); }
  QString name() const;
  QString source() const; // for sshfs
  QString below() const;  // `folder` as seen from the connection
};

namespace SftpPlaces {
// Local folder that holds the connections. The same after every start, so
// bookmarks and saved thumbnails keep working. Nothing in the program ever
// clears it, and what is below is mounted for reading only.
QString root();
bool contains(const QString &path);
// The connection (its folder below root) that `path` belongs to.
QString connectionOf(const QString &path);
// Servers used before, newest first. Never a password.
QString filename();
QList<SftpPlace> read();
void remember(const SftpPlace &place);
void forget(const SftpPlace &place);
// Where `path`, saved while a server was connected, is on that server.
// Only for servers that are still remembered.
std::optional<SftpPlace> placeOf(const QString &path);
// The same for any path below root(), told by its name alone. `path` is as the
// server has it: from "/", or from the home folder.
struct Remote {
  SftpPlace server; // without a folder
  QString path;
  QString text() const { return server.address() + ":" + path; }
};
std::optional<Remote> remote(const QString &path);
} // namespace SftpPlaces

// What this system has for the connection.
struct SftpTools {
  QString sshfs, ssh, unmount;
  bool rootOnly = false; // OpenBSD: only root may mount
  static SftpTools find();
  bool ready() const {
    return !sshfs.isEmpty() && !ssh.isEmpty() && !unmount.isEmpty();
  }
  // The command that adds what is missing.
  static QString installCommand();
  // For systems where only root may mount.
  static QString rootCommand(const SftpPlace &place);
};

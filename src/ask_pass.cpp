#include "ask_pass.h"
#include <QFile>
#include <QSocketNotifier>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
namespace {
constexpr qsizetype longest = 16 * 1024;
bool address(const QByteArray &path, sockaddr_un &out) {
  std::memset(&out, 0, sizeof out);
  out.sun_family = AF_UNIX;
  if (path.isEmpty() || size_t(path.size()) >= sizeof out.sun_path)
    return false;
  std::memcpy(out.sun_path, path.constData(), size_t(path.size()));
  return true;
}
bool sendAll(int fd, const char *data, size_t size) {
  while (size) {
    const auto n = ::send(fd, data, size, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return false;
    data += n;
    size -= size_t(n);
  }
  return true;
}
// Not optimised away, unlike a memset of memory about to be freed.
void wipe(char *data, size_t size) {
  for (volatile char *p = data; size--; ++p)
    *p = 0;
}
} // namespace

int AskPass::answerSsh(int argc, char **argv) {
  const char *where = std::getenv("KY_PRISM_ASKPASS");
  if (!where || !*where || argc != 2)
    return -1;
  sockaddr_un to;
  const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0 || !address(where, to) ||
      ::connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof to))
    return 1;
  const char *hint = std::getenv("SSH_ASKPASS_PROMPT");
  QByteArray question = QByteArray(hint ? hint : "") + "\n" +
                        QByteArray(argv[1]).left(longest / 2);
  question.append('\0');
  if (!sendAll(fd, question.constData(), size_t(question.size())))
    return 1;
  char reply[4096];
  size_t got = 0;
  while (got < sizeof reply) {
    const auto n = ::read(fd, reply + got, sizeof reply - got);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      break;
    got += size_t(n);
  }
  ::close(fd);
  // The first byte says that there is an answer; an empty one is an answer.
  const bool accepted = got > 0 && reply[0] == 'y';
  if (accepted) {
    std::fwrite(reply + 1, 1, got - 1, stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
  }
  wipe(reply, sizeof reply);
  return accepted ? 0 : 1;
}

AskPass::~AskPass() { close(); }
bool AskPass::listen(const QString &socketPath) {
  close();
  const auto path = QFile::encodeName(socketPath);
  sockaddr_un at;
  if (!address(path, at))
    return false;
  server = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (server < 0)
    return false;
  ::unlink(path.constData());
  // Its folder is open to this user only (0700) before the socket exists.
  if (::bind(server, reinterpret_cast<sockaddr *>(&at), sizeof at) ||
      ::chmod(path.constData(), S_IRUSR | S_IWUSR) || ::listen(server, 4)) {
    ::close(server);
    server = -1;
    return false;
  }
  where = socketPath;
  incoming = new QSocketNotifier(server, QSocketNotifier::Read, this);
  QObject::connect(incoming, &QSocketNotifier::activated, this,
                   [this] { accept(); });
  return true;
}
void AskPass::close() {
  drop();
  if (incoming) {
    incoming->setEnabled(false);
    incoming->deleteLater();
    incoming = nullptr;
  }
  if (server >= 0) {
    ::close(server);
    ::unlink(QFile::encodeName(where).constData());
    server = -1;
  }
  where.clear();
}
void AskPass::accept() {
  if (client || server < 0)
    return;
  const int fd = ::accept(server, nullptr, nullptr);
  if (fd < 0)
    return;
  ::fcntl(fd, F_SETFD, FD_CLOEXEC);
  ::fcntl(fd, F_SETFL, O_NONBLOCK);
  client = std::make_unique<Client>();
  client->fd = fd;
  client->notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
  QObject::connect(client->notifier, &QSocketNotifier::activated, this,
                   [this] { receive(); });
  // The next one is taken when this one is done.
  incoming->setEnabled(false);
}
void AskPass::receive() {
  if (!client)
    return;
  char part[2048];
  const auto n = ::read(client->fd, part, sizeof part);
  if (n < 0 && (errno == EINTR || errno == EAGAIN))
    return;
  if (n <= 0) {
    const bool open = client->complete;
    drop();
    if (open && gone)
      gone();
    return;
  }
  if (client->complete)
    return; // nothing more is expected
  client->received.append(part, qsizetype(n));
  const auto end = client->received.indexOf('\0');
  if (end < 0) {
    if (client->received.size() > longest)
      drop();
    return;
  }
  client->complete = true;
  const auto line = client->received.indexOf('\n');
  if (line < 0 || line > end) {
    drop();
    return;
  }
  const auto hint = client->received.left(line);
  Question question;
  question.text =
      QString::fromUtf8(client->received.mid(line + 1, end - line - 1))
          .trimmed();
  question.kind = hint == "none"      ? Question::Notice
                  : hint == "confirm" ? Question::Confirm
                  : question.text.contains("(yes/no") ? Question::Server
                                                      : Question::Secret;
  if (asked)
    asked(question);
  else
    drop();
}
void AskPass::answer(std::optional<QByteArray> text) {
  if (client && client->complete && text) {
    QByteArray reply = "y" + *text;
    sendAll(client->fd, reply.constData(), size_t(reply.size()));
    wipe(reply.data(), size_t(reply.size()));
  }
  if (text)
    wipe(text->data(), size_t(text->size()));
  drop();
}
void AskPass::drop() {
  if (client) {
    client->notifier->setEnabled(false);
    client->notifier->deleteLater();
    ::close(client->fd);
    client.reset();
  }
  if (incoming)
    incoming->setEnabled(true);
}

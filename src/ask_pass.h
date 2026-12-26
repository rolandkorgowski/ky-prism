#pragma once
#include <QByteArray>
#include <QObject>
#include <QString>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
class QSocketNotifier;
// ssh asks for a password, for the passphrase of a key, or whether a new
// server is the right one, by starting a program (SSH_ASKPASS). That program
// is ky-prism itself: it hands the question to the window over a socket only
// this user can open, and the answer back to ssh. Passwords are never in an
// argument, in the environment or in a file.
class AskPass : public QObject {
public:
  struct Question {
    enum Kind { Secret, Server, Confirm, Notice } kind = Secret;
    QString text; // as ssh wrote it
  };
  // The whole program, when ssh started it to ask. -1: an ordinary start.
  static int answerSsh(int argc, char **argv);

  AskPass() = default;
  ~AskPass() override;
  bool listen(const QString &socketPath);
  void close();
  QString path() const { return where; }
  // Only one question is open; the next one waits in ssh. Nothing: refused.
  std::function<void(const Question &)> asked;
  void answer(std::optional<QByteArray> text);
  // ssh gave up on the open question (its time ran out, the key was touched).
  std::function<void()> gone;

private:
  struct Client {
    int fd = -1;
    QSocketNotifier *notifier = nullptr;
    QByteArray received;
    bool complete = false;
  };
  int server = -1;
  QSocketNotifier *incoming = nullptr;
  QString where;
  std::unique_ptr<Client> client;
  void accept();
  void receive();
  void drop();
};

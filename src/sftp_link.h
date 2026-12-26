#pragma once
#include "ask_pass.h"
#include "folder_job.h"
#include "sftp_place.h"
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QProcess>
#include <QTimer>
#include <functional>
// One connection to an SSH server: an sshfs process that shows the server as
// a local folder, for reading only. Nothing here waits for the server on the
// interface thread.
//
// The process belongs to this object. Ending it (SIGKILL; there is nothing to
// save) makes every read that waits for the server fail at once, in this
// program and in the kernel, so a server that stopped answering never holds
// up "cancel", the end of the program or another folder for long.
class SftpLink : public QObject {
public:
  enum class State {
    Off,
    Connecting,
    On,
    Again, // lost, being connected again without questions
    Lost
  };
  struct Setup {
    SftpTools tools = SftpTools::find();
    QString askPass;    // the program that ssh starts for its questions
    QString ssh;        // tests: runs instead of ssh
    int connectMs = 30000; // without counting the time a question is open
    int probeMs = 10000;   // how often the server is asked for a sign of life
    int slowMs = 8000;     // no answer for so long: said so
    int deadMs = 45000;    // … for so long: the connection is given up
    // Pauses before connecting again. Only for a login without a password:
    // a wrong guess repeated could get this computer banned by the server.
    QList<int> retryMs = {1000, 3000, 8000, 20000};
  };
  explicit SftpLink(Setup setup);
  ~SftpLink() override;
  // Connects if needed, then opens the folder of `place`. The folder may be
  // another one on the connection that is there already.
  void open(const SftpPlace &place);
  // Gives up connecting or disconnects. Ends every wait for this server.
  void close();
  State state() const { return now; }
  bool slow() const { return silent; }
  QString folder() const { return mountPoint; } // of the connection

  std::function<void(const AskPass::Question &)> asked;
  std::function<void()> questionGone;
  void answer(std::optional<QByteArray> text);
  std::function<void(const QString &path)> opened;
  // `detail` is what ssh or sshfs wrote, to be shown as it is.
  std::function<void(const QString &text, const QString &detail)> failed;
  std::function<void()> changed; // state() or slow()
  // What to say for the messages of sshfs and ssh.
  static QString explain(const QString &messages);

private:
  Setup setup;
  State now = State::Off;
  SftpPlace wanted;
  QString mountPoint, messages;
  QProcess process;
  AskPass questions;
  FolderJob<bool> mounted, looking, probe;
  QTimer patience, pulse, retry;
  QElapsedTimer probeClock;
  int retries = 0;
  bool shared = false; // connected by another window of the program
  bool started = false; // the local folder belongs to this object
  bool secret = false, refused = false, silent = false, questionOpen = false;

  void set(State state);
  void start();
  void look();
  void beat();
  void ended();
  void giveUp(const QString &text, const QString &detail = {});
  void kill();
  void unmount();
};

#pragma once
#include "gtkbase.h"
#include "sftp_link.h"
#include <functional>
#include <memory>
// Photos and videos on SSH servers: the window that connects, the questions
// of ssh, and the connections themselves. Nothing here waits for a server.
class ServerAccess {
  struct Impl;
  std::unique_ptr<Impl> d;

public:
  explicit ServerAccess(GtkWindow *parent, SftpLink::Setup setup);
  ~ServerAccess();
  void present();
  void hide();
  // A path saved while its server was connected (a bookmark): connects and
  // opens it. False when no known server has it.
  bool openPath(const QString &path);
  void connectTo(const SftpPlace &place);
  // Gives up connecting; a connection already made stays.
  void cancel();
  void disconnect(const QString &path); // the server that `path` is on
  // Ends every connection and with it every wait for a server.
  void shutdown();
  bool connecting() const;
  bool visible() const;
  // Tests.
  GtkWindow *window() const;
  QString messageText() const;
  bool answerForTest(const QByteArray &text);

  std::function<void(const QString &path)> opened;
  std::function<void(const QString &text)> status;
  // The folder of a connection works again, or is gone because the user
  // disconnected.
  std::function<void(const QString &folder)> restored, left;
};

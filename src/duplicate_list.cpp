#include "duplicate_list.h"
#include "language.h"
#include "sftp_place.h"
#include <QFileInfo>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <stdexcept>
namespace {
QString tr(const char *text) { return PrismLanguage::text(QString::fromUtf8(text)); }
// One word for sh, csh and fish alike.
QString quoted(const QString &text) {
  return "'" + QString(text).replace("'", "'\\''") + "'";
}
bool plain(const QString &name) {
  return std::none_of(name.cbegin(), name.cend(), [](QChar c) {
    return c.category() == QChar::Other_Control ||
           c.category() == QChar::Separator_Line ||
           c.category() == QChar::Separator_Paragraph;
  });
}
QString harmless(QString name) {
  for (auto &c : name)
    if (!plain(c))
      c = '?';
  return name;
}
QString login(const SftpPlace &server) {
  return (server.user.isEmpty() ? QString() : server.user + "@") + server.host;
}
QString ssh(const SftpPlace &server, const char *options = "") {
  return "ssh " + QString(options) +
         (server.port ? QString("-p %1 ").arg(server.port) : QString()) +
         login(server);
}
QString word(bool remove) { return tr(remove ? "usun" : "proba"); }
// How a path of the list is written: as the server has it.
QString written(const QString &path) {
  const auto remote = SftpPlaces::remote(path);
  if (!remote)
    return path;
  return remote->path.startsWith('/') ? remote->path : "./" + remote->path;
}
} // namespace

bool DuplicateList::onServer() const { return SftpPlaces::remote(root).has_value(); }
QString DuplicateList::suggestedName(const QDate &day) const {
  const auto remote = SftpPlaces::remote(root);
  QString name = tr("duplikaty");
  if (remote)
    name += "-" + QString(remote->server.host).replace(':', '-').replace('%', '-');
  return name + "-" + day.toString(Qt::ISODate) + (remote ? ".sh" : ".txt");
}
QString DuplicateList::command(const QString &path, bool remove) const {
  const auto remote = SftpPlaces::remote(root);
  if (!remote)
    return {};
  return ssh(remote->server) + " sh -s " + word(remove) + " < " + quoted(path);
}
DuplicateList::Written DuplicateList::write(const QString &name,
                                            const QDateTime &when) const {
  Written out;
  DuplicateSummary all;
  QString list;
  qint64 bytes = 0;
  for (const auto &group : groups) {
    all.add(group, group.paths.size() - 1);
    list += "\n# " + tr(group.video ? "Film" : "Zdjęcie") +
            QString(", %1 × %2 B, MD5 %3\n")
                .arg(group.paths.size())
                .arg(group.size)
                .arg(group.md5);
    // Those that stay first: the program below needs one of them.
    for (const bool going : {false, true})
      for (const auto &path : group.paths) {
        if (chosen.contains(path) != going)
          continue;
        const QString line = written(path);
        if (!plain(line)) {
          ++out.left;
          list += "# " + tr("nazwa ze znakiem sterującym, pominięta") + ": " +
                  harmless(line) + "\n";
          continue;
        }
        list += (going ? "- " : "= ") + line + "\n";
        if (going) {
          ++out.chosen;
          bytes += group.size;
        }
      }
  }
  QStringList head;
  const auto amount = [](const char *what, int copies, qint64 size, int in) {
    return QString("%1: %2, %3 B").arg(tr(what)).arg(copies).arg(size) +
           (in ? QString(", %1: %2").arg(tr("grupy")).arg(in) : QString());
  };
  const auto remote = SftpPlaces::remote(root);
  head << tr("Lista duplikatów") + " — ky-prism, " +
              when.toString("yyyy-MM-dd HH:mm")
       << tr("Przeszukany folder") + ": " +
              harmless(remote ? remote->text() : root)
       << QString() << amount("Duplikaty", all.all.copies, all.all.bytes, all.all.groups)
       << amount("Zdjęcia", all.photos.copies, all.photos.bytes, all.photos.groups)
       << amount("Filmy", all.videos.copies, all.videos.bytes, all.videos.groups)
       << amount("Zaznaczone do usunięcia", out.chosen, bytes, 0) << QString()
       << tr("Pliki jednej grupy mają identyczną zawartość:")
       << "  =  " + tr("zostaje") << "  -  " + tr("do usunięcia");
  if (!remote) {
    out.text = ("# " + head.join("\n# ") + "\n" + list).toUtf8();
    out.text.replace("# \n", "#\n");
    return out;
  }
  const auto &server = remote->server;
  const QString file = quoted(harmless(name)), there = "duplikaty-ky-prism.sh",
                admin = ssh(server, "-t ") + " %1 " + there + " " + word(false) +
                        "   # %2";
  const auto scpHost = QString(server.host).contains(':')
                           ? "[" + server.host + "]"
                           : server.host;
  head << QString()
       << tr("ky-prism niczego na serwerze nie usuwa. Możesz to zrobić sam tym")
       << tr("plikiem. Polecenia wpisz na swoim komputerze, w folderze z plikiem:")
       << QString() << "  " + command({}, false).chopped(2) + file + "   # " +
                           tr("próba, nic nie usuwa")
       << "  " + command({}, true).chopped(2) + file + "   # " +
              tr("usuwa na stałe")
       << QString()
       << tr("Są takie same, gdy na serwerze jest Ubuntu, Debian, Arch, Omarchy,")
       << tr("Fedora, RHEL, FreeBSD albo OpenBSD. Tuż przed usunięciem każdy plik")
       << tr("jest tam porównywany bajt po bajcie z kopią, która zostaje. Pliki")
       << tr("zmienione, dowiązania i drugie nazwy tego samego pliku są pomijane.")
       << QString()
       << tr("Gdy pliki należą do innego użytkownika serwera, skopiuj ten plik na")
       << tr("serwer. Najpierw próba, potem to samo ze słowem „%1” na końcu:")
              .arg(word(true))
       << QString()
       << "  scp " + (server.port ? QString("-P %1 ").arg(server.port) : QString()) +
              file + " " + (server.user.isEmpty() ? QString() : server.user + "@") +
              scpHost + ":" + there
       << "  " + admin.arg("sudo sh", "Ubuntu, Debian, Arch, Omarchy, Fedora, RHEL")
       << "  " + admin.arg("doas sh", "OpenBSD")
       << "  " + ssh(server, "-t ") + " \"su -m root -c 'sh " + there + " " +
              word(false) + "'\"   # FreeBSD"
       << QString() << tr("Gdy na serwerze brakuje programu cmp:") << QString()
       << "  sudo apt install diffutils      # Ubuntu, Debian"
       << "  sudo pacman -S diffutils        # Arch, Omarchy"
       << "  sudo dnf install diffutils      # Fedora, RHEL" << QString();
  if (remote->path.startsWith('/'))
    head << tr("Serwer NAS może pokazywać przez SFTP krótsze ścieżki niż ma naprawdę.")
         << tr("Dopisz wtedy ich początek po słowie „%1” albo „%2”, na przykład:")
                .arg(word(false), word(true))
         << QString() << "  " + ssh(server) + " sh -s " + word(false) +
                             " /volume1 < " + file
         << QString();
  // The list comes first: of a file cut short nothing is run.
  QString program = QStringLiteral(R"sh(
KONIEC
}
LC_ALL=C
export LC_ALL
case ${1-} in
usun | delete) delete=1 ;;
'' | proba | test) delete= ;;
*)
  printf '%s\n' @word@ >&2
  exit 2
  ;;
esac
start=${2-}
if ! [ / -ef / ] || [ / -ef /dev/null ]; then
  printf '%s\n' @shell@ >&2
  exit 1
fi
if ! command -v cmp >/dev/null 2>&1; then
  printf '%s\n' @cmp@ >&2
  exit 1
fi
skip() {
  skipped=$((skipped + 1))
  printf '%s (%s): %s\n' @skipped@ "$1" "$file"
}
list | {
  count=0 skipped=0 missing=0 stays=
  while IFS= read -r line; do
    file=$start${line#??}
    case $line in
    '') stays= ;;
    '= '*)
      if [ -z "$stays" ] && [ -f "$file" ] && ! [ -L "$file" ]; then
        stays=$file
      fi
      ;;
    '- '*)
      away=$file.ky-prism
      if [ -L "$file" ]; then
        skip @link@
      elif ! [ -f "$file" ]; then
        missing=$((missing + 1))
        skip @gone@
      elif [ -z "$stays" ]; then
        skip @alone@
      elif ! [ ! "$file" -ef "$stays" ]; then
        skip @same@
      elif ! cmp -s "$file" "$stays" </dev/null; then
        skip @different@
      elif [ -z "$delete" ]; then
        count=$((count + 1))
        printf '%s: %s\n' @would@ "$file"
      elif [ -e "$away" ] || [ -L "$away" ] || ! mv "$file" "$away" </dev/null; then
        skip @denied@
      elif ! (: <"$stays") 2>/dev/null; then
        # The disk shows one file in two places (mergerfs, Unraid): put back.
        mv "$away" "$file" </dev/null
        skip @same@
      elif rm -f "$away" </dev/null; then
        count=$((count + 1))
        printf '%s: %s\n' @did@ "$file"
      else
        mv "$away" "$file" </dev/null
        skip @denied@
      fi
      ;;
    esac
  done
  if [ -n "$delete" ]; then
    printf '%s: %s. %s: %s.\n' @deleted@ "$count" @left@ "$skipped"
  else
    printf '%s: %s. %s: %s. %s\n' @going@ "$count" @left@ "$skipped" @trial@
  fi
  if [ "$missing" -gt 0 ] && [ "$count" -eq 0 ]; then
    printf '%s\n' @nas@
  fi
}
)sh");
  const auto say = [&](const char *mark, const QString &text) {
    program.replace("@" + QString(mark) + "@", quoted(text));
  };
  say("word", tr("Pierwsze słowo to „%1” albo „%2”.").arg(word(false), word(true)));
  say("shell", tr("Ten serwer nie umie porównać, czy dwie ścieżki to jeden plik. "
                  "Nic nie usunięto."));
  say("cmp", tr("Na serwerze brakuje programu cmp. Podpowiedzi są na początku "
                "listy. Nic nie usunięto."));
  say("skipped", tr("pominięto"));
  say("link", tr("dowiązanie"));
  say("gone", tr("nie ma takiego pliku"));
  say("alone", tr("nie ma kopii, która miała zostać"));
  say("same", tr("to ten sam plik co kopia, która zostaje"));
  say("different", tr("zawartość jest inna"));
  say("denied", tr("brak prawa do zmian"));
  say("would", tr("do usunięcia"));
  say("did", tr("usunięto"));
  say("deleted", tr("Usunięto"));
  say("going", tr("Do usunięcia"));
  say("left", tr("Pominięto"));
  say("trial", tr("To była próba, nic nie usunięto."));
  say("nas", tr("Nie ma żadnego z tych plików. Serwer może pokazywać przez SFTP "
                "inne ścieżki: zobacz podpowiedź na początku listy."));
  out.text = ("#!/bin/sh\n# " + head.join("\n# ") + "\nlist() {\ncat <<'KONIEC'\n" +
              list + program.mid(1))
                 .toUtf8();
  out.text.replace("# \n", "#\n");
  return out;
}
DuplicateList::Written
DuplicateList::save(const QString &path,
                    const std::shared_ptr<std::atomic_bool> &token) const {
  const auto out = write(QFileInfo(path).fileName(), QDateTime::currentDateTime());
  QFile file(path);
  const auto refuse = [&](const QString &why) {
    throw std::runtime_error((tr("Nie zapisano listy") + ": " + why).toStdString());
  };
  if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly))
    refuse(QFileInfo::exists(path) ? tr("plik o tej nazwie już istnieje")
                                   : file.errorString());
  bool fine = true;
  for (qsizetype at = 0; fine && at < out.text.size(); at += 1 << 20) {
    const auto part = std::min<qsizetype>(1 << 20, out.text.size() - at);
    fine = !token->load() && file.write(out.text.constData() + at, part) == part;
  }
  fine = fine && file.flush();
  if (!fine) {
    const QString why = token->load() ? tr("Anulowano.") : file.errorString();
    file.remove(); // made here a moment ago
    refuse(why);
  }
  return out;
}

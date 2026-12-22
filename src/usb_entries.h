#pragma once
// lsblk JSON parser shared by every front end (QtCore only).
#include <QByteArray>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <algorithm>
#include <functional>
struct UsbEntry {
  QString device, label, mount;
  // The rest is only shown: empty or 0 when the system does not know it.
  QString filesystem, model; // the model belongs to the whole drive
  qint64 size = 0;           // bytes
  bool removable = false;    // a flash drive or a card, not a hard disk
};
// Only columns that every supported lsblk knows: an unknown one is an error.
inline QStringList usbListArguments() {
  return {"--json", "--bytes", "--paths", "--output",
          "NAME,TYPE,TRAN,RM,FSTYPE,MOUNTPOINTS,LABEL,SIZE,MODEL"};
}
// The name to show, on one line: the label, else the model, else empty.
inline QString usbName(const UsbEntry &entry) {
  const QString label = entry.label.simplified();
  return label.isEmpty() ? entry.model.simplified() : label;
}
inline QList<UsbEntry> usbEntries(const QByteArray &json) {
  QList<UsbEntry> result;
  if (json.size() > 2 * 1024 * 1024)
    return result;
  auto doc = QJsonDocument::fromJson(json);
  if (!doc.isObject())
    return result;
  std::function<void(QJsonArray, bool, bool, QString, int)> visit =
      [&](QJsonArray rows, bool parentUsb, bool parentRemovable,
          QString parentModel, int depth) {
    if (depth > 8)
      return;
    for (const auto &row : rows) {
      if (result.size() >= 64)
        return;
      auto o = row.toObject();
      bool removable = parentRemovable || o["rm"].toBool();
      bool usb = parentUsb || o["tran"].toString() == "usb" || removable;
      QString model = o["model"].toString().simplified();
      if (model.isEmpty())
        model = parentModel;
      QString device = o["name"].toString(), fs = o["fstype"].toString();
      bool valid = device.startsWith("/dev/") && !device.contains("..") &&
                   QRegularExpression("^/dev/[a-zA-Z0-9_./-]+$")
                       .match(device)
                       .hasMatch();
      if (usb && valid && !fs.isEmpty() && fs != "swap" &&
          fs != "crypto_LUKS" && fs != "LVM2_member" &&
          fs != "linux_raid_member") {
        QString mount;
        for (const auto &m : o["mountpoints"].toArray())
          if (m.isString() && QDir::isAbsolutePath(m.toString()) &&
              m.toString() != "/") {
            mount = m.toString();
            break;
          }
        UsbEntry entry;
        entry.device = device;
        entry.label = o["label"].toString();
        entry.mount = mount;
        entry.filesystem = fs;
        entry.model = model;
        // A number, or the same number as text in older versions.
        entry.size = std::max<qint64>(0, o["size"].toVariant().toLongLong());
        entry.removable = removable;
        result.append(entry);
      }
      visit(o["children"].toArray(), usb, removable, model, depth + 1);
    }
  };
  visit(doc.object()["blockdevices"].toArray(), false, false, {}, 0);
  return result;
}

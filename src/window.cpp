#include "vtium-qt/src/main.rs.h"
#include <QApplication>
#include <QFontDatabase>
#include <QKeyEvent>
#include <QPainter>
#include <QProcess>
#include <QSocketNotifier>
#include <QTimer>
#include <QWidget>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <pty.h>
#include <unistd.h>

// Qt key codes for editing and navigation do not have printable text.
// vtium-term expects X11 keysyms even if Qt runs under Wayland.
static uint32_t keysym(int key) {
  switch (key) {
  case Qt::Key_Return:
  case Qt::Key_Enter:
    return 0xff0d;
  case Qt::Key_Escape:
    return 0xff1b;
  case Qt::Key_Backspace:
    return 0xff08;
  case Qt::Key_Tab:
    return 0xff09;
  case Qt::Key_Backtab:
    return 0xfe20;
  case Qt::Key_Delete:
    return 0xffff;
  case Qt::Key_Insert:
    return 0xff63;
  case Qt::Key_Home:
    return 0xff50;
  case Qt::Key_End:
    return 0xff57;
  case Qt::Key_Left:
    return 0xff51;
  case Qt::Key_Up:
    return 0xff52;
  case Qt::Key_Right:
    return 0xff53;
  case Qt::Key_Down:
    return 0xff54;
  case Qt::Key_PageUp:
    return 0xff55;
  case Qt::Key_PageDown:
    return 0xff56;
  default:
    return key >= Qt::Key_F1 && key <= Qt::Key_F12 ? 0xffbe + key - Qt::Key_F1
                                                   : 0;
  }
}

// Use the same cell edges as the background. A font's ink can end a
// pixel before the edge, which shows through solid areas of ANSI art.
static bool paintBlock(QPainter &p, const QRect &box, const QString &text,
                       QColor ink) {
  if (text.size() != 1)
    return false;
  const auto u = text.front().unicode();
  QRectF part(box);
  if (u == 0x2580)
    part.setHeight(part.height() / 2);
  else if (u >= 0x2581 && u <= 0x2588)
    part.setTop(part.top() + part.height() * (0x2588 - u) / 8);
  else if (u >= 0x2589 && u <= 0x258f)
    part.setWidth(part.width() * (0x2590 - u) / 8);
  else if (u == 0x2590)
    part.setLeft(part.left() + part.width() / 2);
  else if (u == 0x2594)
    part.setHeight(part.height() / 8);
  else if (u == 0x2595)
    part.setLeft(part.left() + part.width() * 7 / 8);
  else
    return false;
  p.fillRect(part, ink);
  return true;
}

class Window final : public QWidget {
  rust::Box<Engine> term = engine();
  QProcess shell;
  int master = -1;
  QSocketNotifier input{QSocketNotifier::Read};
  QSocketNotifier output{QSocketNotifier::Write};
  QByteArray pending;
  int cw, ch, baseline;
  int cols = 80, rows = 24;
  bool checking = false, verified = false;

  void fail(const char *message) {
    std::fprintf(stderr, "%s\n", message);
    QCoreApplication::exit(1);
  }

  void flush() {
    if (!pending.isEmpty()) {
      auto n = ::write(master, pending.constData(), pending.size());
      if (n > 0)
        pending.remove(0, n);
      else if (n < 0 && errno != EAGAIN && errno != EINTR)
        return fail("PTY write failed");
    }
    output.setEnabled(!pending.isEmpty());
  }

  void send(const rust::Vec<uint8_t> &bytes) {
    if (bytes.empty())
      return;
    // A child may keep sending queries without reading any replies.
    if (bytes.size() > 1024 * 1024 ||
        pending.size() + bytes.size() > 1024 * 1024)
      return fail("PTY output queue exceeded 1 MiB");
    pending.append(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    flush();
  }

  void readMaster() {
    uint8_t buffer[8192];
    auto n = ::read(master, buffer, sizeof buffer);
    if (n > 0) {
      send(term->feed({buffer, size_t(n)}));
      update();
    } else if (n == 0 || errno == EIO) {
      input.setEnabled(false);
    } else if (errno != EAGAIN && errno != EINTR)
      fail("PTY read failed");
  }

  void paintEvent(QPaintEvent *) override {
    QPainter p(this);
    p.fillRect(rect(), Qt::black);
    auto frame = term->snapshot();
    auto cells = frame->cells();
    for (size_t i = 0; i < cells.size(); ++i) {
      auto &c = cells[i];
      if (!c.columns)
        continue;
      int x = int(i % cols) * cw, y = int(i / cols) * ch;
      QRect box(x, y, cw * c.columns, ch);
      p.fillRect(box, QColor::fromRgb(c.bg));
      if (!c.text.empty()) {
        auto text = QString::fromUtf8(c.text.data(), c.text.size());
        auto ink = QColor::fromRgb(c.fg);
        if (!paintBlock(p, box, text, ink)) {
          p.setClipRect(box);
          p.setPen(ink);
          p.drawText(x, y + baseline, text);
          p.setClipping(false);
        }
      }
      if (c.cursor)
        p.fillRect(x, y + ch - 2, cw, 2, QColor::fromRgb(c.fg));
    }
  }

  void resizeEvent(QResizeEvent *) override {
    cols = std::clamp(width() / cw, 1, 500);
    rows = std::clamp(height() / ch, 1, 250);
    if (master < 0)
      return;
    winsize size{uint16_t(rows), uint16_t(cols), 0, 0};
    if (ioctl(master, TIOCSWINSZ, &size) < 0)
      return fail("Cannot resize PTY");
    send(term->resize(cols, rows, cw, ch));
  }

  bool event(QEvent *e) override {
    // Tab belongs to the shell, including when Qt would move focus.
    if (e->type() != QEvent::KeyPress)
      return QWidget::event(e);
    auto k = static_cast<QKeyEvent *>(e);
    auto m = k->modifiers();
    uint8_t flags = (m.testFlag(Qt::ShiftModifier) ? 1 : 0) |
                    (m.testFlag(Qt::ControlModifier) ? 4 : 0) |
                    (m.testFlag(Qt::AltModifier) ? 8 : 0);
    auto sym = keysym(k->key());
    if ((flags & 4) && k->key() >= Qt::Key_Space &&
        k->key() <= Qt::Key_AsciiTilde)
      sym = QChar(k->key()).toLower().unicode();
    auto text = k->text().toUtf8();
    send(term->key(sym, flags, {text.constData(), size_t(text.size())}));
    return true;
  }

  void typeLine(QString line) {
    for (QChar ch : line) {
      QKeyEvent key(QEvent::KeyPress, ch.toUpper().unicode(), Qt::NoModifier,
                    QString(ch));
      QApplication::sendEvent(this, &key);
    }
    QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(this, &enter);
  }

  void selfTest() {
    resize(91 * cw, 27 * ch);
    // Read DSR in raw mode. Echoed command text cannot satisfy the color check.
    typeLine(
        R"sh(stty raw -echo; printf '\033[5n'; r=$(dd bs=1 count=4 2>/dev/null); stty sane; if test "$r" = "$(printf '\033[0n')";
        then printf '\033[2J\033[H\033[48;2;12;45;78mOK '; stty size; printf '\033[38;2;10;240;127m██\r\n▀▄▌▐'; fi)sh");
    auto poll = new QTimer(this);
    connect(poll, &QTimer::timeout, this, [this, poll] {
      auto frame = term->snapshot();
      auto cells = frame->cells();
      if (cells.size() != 91 * 27)
        return;
      QByteArray line;
      for (int i = 0; i < 8; ++i) {
        auto &text = cells[i].text;
        line += text.empty() ? QByteArray(" ")
                             : QByteArray(text.data(), text.size());
      }
      if (line != "OK 27 91" || cells[2 * 91 + 3].text.empty())
        return;
      auto image = grab().toImage();
      if (image.pixelColor(int(2.5 * cw * image.devicePixelRatio()), 1) !=
          QColor(12, 45, 78))
        return fail("Qt background color differs from the engine");
      // Check every pixel where adjacent full blocks meet, then the
      // two sides of each horizontal and vertical half block.
      auto ratio = image.devicePixelRatio();
      auto ink = QColor(10, 240, 127);
      auto paper = QColor(12, 45, 78);
      for (int y = qRound(ch * ratio); y < qRound(2 * ch * ratio); ++y)
        for (int x = 0; x < qRound(2 * cw * ratio); ++x)
          if (image.pixelColor(x, y) != ink)
            return fail("Qt left a gap in a solid block");
      for (int i = 0; i < 4; ++i)
        for (int half = 0; half < 2; ++half) {
          auto x = (i + (i < 2 ? 0.5 : 0.25 + half * 0.5)) * cw;
          auto y = (2 + (i < 2 ? 0.25 + half * 0.5 : 0.5)) * ch;
          if (image.pixelColor(int(x * ratio), int(y * ratio)) !=
              (half == i % 2 ? ink : paper))
            return fail("Qt drew the wrong half of a block");
        }
      poll->stop();
      verified = true;
      typeLine("exit 0");
    });
    poll->start(20);
    QTimer::singleShot(6000, this, [this] { fail("Shell check timed out"); });
  }

public:
  Window() {
    setWindowTitle("VTium");
    auto f = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    f.setPixelSize(17);
    setFont(f);
    cw = std::max(1, fontMetrics().horizontalAdvance('M'));
    ch = std::max(1, fontMetrics().height());
    baseline = fontMetrics().ascent();
    setMinimumSize(20 * cw, 4 * ch);
    resize(cols * cw,
           (qEnvironmentVariableIsSet("VTIUM_REVIEW_SHELL") ? 30 : rows) * ch);
  }

  bool start(bool check) {
    checking = check;
    int slave;
    winsize size{uint16_t(rows), uint16_t(cols), 0, 0};
    if (openpty(&master, &slave, nullptr, nullptr, &size) < 0) {
      std::perror("openpty");
      return false;
    }
    if (fcntl(master, F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(master, F_SETFD, FD_CLOEXEC) < 0) {
      std::perror("fcntl");
      ::close(slave);
      return false;
    }
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("TERM", "xterm-256color");
    env.insert("COLORTERM", "truecolor");
    env.remove("LINES");
    env.remove("COLUMNS");
    if (check) {
      env.remove("ENV");
      env.remove("BASH_ENV");
      env.insert("PS1", "$ ");
    }
    shell.setProcessEnvironment(env);
    shell.setProcessChannelMode(QProcess::ForwardedChannels);
    shell.setInputChannelMode(QProcess::ForwardedInputChannel);
    shell.setChildProcessModifier([this, slave] {
      if (setsid() < 0 || ioctl(slave, TIOCSCTTY, 0) < 0)
        shell.failChildProcessModifier("attach slave", errno);
      for (int fd = 0; fd <= 2; ++fd)
        if (dup2(slave, fd) < 0)
          shell.failChildProcessModifier("redirect slave", errno);
      if (slave > 2)
        ::close(slave);
    });
    shell.start(check ? "/bin/sh" : env.value("SHELL", "/bin/sh"), {"-i"});
    bool started = shell.waitForStarted(3000);
    ::close(slave);
    if (!started) {
      qCritical() << shell.errorString();
      return false;
    }
    connect(&shell, &QProcess::finished, this,
            [this](int code, QProcess::ExitStatus status) {
              if (status != QProcess::NormalExit || (checking && !verified))
                return fail("Shell ended unexpectedly");
              if (checking && code == 0)
                std::puts(
                    "Qt, PTY, keyboard, size, DSR, color and blocks verified");
              QCoreApplication::exit(code);
            });
    input.setSocket(master);
    output.setSocket(master);
    output.setEnabled(false);
    connect(&input, &QSocketNotifier::activated, this,
            [this] { readMaster(); });
    connect(&output, &QSocketNotifier::activated, this, [this] { flush(); });
    input.setEnabled(true);
    if (check)
      QTimer::singleShot(0, this, [this] { selfTest(); });
    return true;
  }

  bool passed() const {
    return verified && shell.state() == QProcess::NotRunning;
  }

  ~Window() override {
    shell.disconnect(this);
    input.setEnabled(false);
    output.setEnabled(false);
    if (master >= 0)
      ::close(master);
    if (shell.state() != QProcess::NotRunning && !shell.waitForFinished(500)) {
      shell.kill();
      shell.waitForFinished(1000);
    }
  }
};

int run(bool check) {
  int argc = 1;
  char name[] = "vtium-qt";
  char *argv[] = {name, nullptr};
  QApplication app(argc, argv);
  Window window;
  if (!window.start(check))
    return 1;
  window.show();
  const int code = app.exec();
  return check && !window.passed() ? 1 : code;
}

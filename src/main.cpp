// anyplay-decklink: the DeckLink helper program of AnyPlay (ADR 0013 of sethdotfm/anyplay).
// stdin carries commands from AnyPlay and stdout carries events. stderr is the log.
#include <cstdio>
#include <cstdlib>
#include <memory>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <csignal>
#endif

#include "session.h"

namespace {

// Reads one line without its newline. A line over the limit comes back empty with `too_long`.
bool read_line(std::string& line, bool& too_long) {
    line.clear();
    too_long = false;
    int c;
    while ((c = std::fgetc(stdin)) != EOF && c != '\n') {
        if (line.size() < kMaxLine) line += static_cast<char>(c);
        else too_long = true;
    }
    return c != EOF || !line.empty();
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#else
    std::signal(SIGPIPE, SIG_IGN);
    for (const int s : {SIGTERM, SIGINT, SIGHUP}) {
        std::signal(s, [](int) {
            SharedArea::unlink_live();
            std::_Exit(1);
        });
    }
#endif
    // Leaked on purpose: their threads can run until the process ends.
    auto* events = new PipeWriter([] {
        SharedArea::unlink_live();
        std::_Exit(1);
    });
    auto* cards = make_cards(argc, argv).release();
    auto session = std::make_unique<Session>(*cards, *events);
    session->hello();

    std::string line;
    bool too_long = false;
    while (read_line(line, too_long)) {
        if (too_long) {
            session->line_too_long();
        } else if (line.find_first_not_of(" \t\r") != std::string::npos &&
                   !session->command(line)) {
            break;
        }
    }
    session.reset();
    events->drain(std::chrono::seconds(1));
    std::_Exit(0);
}

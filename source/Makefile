CC = gcc
CFLAGS = -m32 -O3 -Wall -Wextra -std=c11 -pthread

SRCS = uci.c board.c movegen.c eval.c hce_weights.c nnue.c nnue_embed.S tt.c book.c tb.c search.c tables.c bitboard.c
HDRS = marty.h tables.h bitboard.h hce_weights.h hce_eval.h nnue.h marty.nnue
OBJS = uci.o board.o movegen.o eval.o hce_weights.o nnue.o nnue_embed.o tt.o book.o tb.o search.o tables.o bitboard.o
TARGET = marty_uci

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS)

%.o: %.c $(HDRS)
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET) marty_uci_x64 marty_uci.exe marty_uci_x64.exe marty_uci_mac_arm64 marty_uci_mac_intel *.gcda *.gcno *.pdb

win32: $(SRCS) $(HDRS)
	zig cc -target x86-windows-gnu -O3 -Wall -Wextra -std=c11 -o marty_uci.exe $(SRCS)

macos: $(SRCS) $(HDRS)
	zig cc -target x86_64-macos -O3 -mpopcnt -mavx2 -Wall -Wextra -std=c11 -pthread -o marty_uci_mac_intel $(SRCS)
	zig cc -target aarch64-macos -O3 -Wall -Wextra -std=c11 -pthread -o marty_uci_mac_arm64 $(SRCS)

win64: $(SRCS) $(HDRS)
	zig cc -target x86_64-windows-gnu -O3 -mpopcnt -mavx2 -Wall -Wextra -std=c11 -o marty_uci_x64.exe $(SRCS)

linux32: $(SRCS) $(HDRS)
	zig cc -target x86-linux-gnu -O3 -Wall -Wextra -std=c11 -pthread -o marty_uci $(SRCS)

linux64: $(SRCS) $(HDRS)
	gcc -m64 -O3 -flto=auto -mpopcnt -mavx2 -Wall -Wextra -std=c11 -pthread -o marty_uci_x64 $(SRCS)

pgo: $(SRCS) $(HDRS)
	rm -f *.gcda *.gcno
	gcc -m64 -O3 -flto=auto -mpopcnt -mavx2 -fprofile-generate -Wall -Wextra -std=c11 -pthread -o marty_uci_x64 $(SRCS)
	python3 -c 'import subprocess; p=subprocess.Popen(["./marty_uci_x64"],stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True); cmds=[("uci","uciok"),("setoption name Book value false\nsetoption name Hash value 64\nisready","readyok"),("position startpos\ngo depth 13","bestmove"),("position fen r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1\ngo depth 12","bestmove"),("position fen 8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1\ngo depth 15","bestmove"),("position fen r4rk1/1pp1qppp/p1np1n2/2b1p1B1/2B1P1b1/P1NP1N2/1PP1QPPP/R4RK1 w - - 0 10\ngo depth 13","bestmove"),("setoption name UseNNUE value false\nposition startpos\ngo depth 12","bestmove")]; [ (p.stdin.write(c+"\n"), p.stdin.flush(), next(l for l in p.stdout if l.startswith(w))) for c,w in cmds ]; p.stdin.write("quit\n"); p.stdin.flush(); p.wait()'
	gcc -m64 -O3 -flto=auto -mpopcnt -mavx2 -fprofile-use -fprofile-correction -Wall -Wextra -std=c11 -pthread -o marty_uci_x64 $(SRCS)
	rm -f *.gcda *.gcno

pgo-native: $(SRCS) $(HDRS)
	rm -f *.gcda *.gcno
	gcc -m64 -O3 -flto=auto -march=native -fprofile-generate -Wall -Wextra -std=c11 -pthread -o marty_uci_x64 $(SRCS)
	python3 -c 'import subprocess; p=subprocess.Popen(["./marty_uci_x64"],stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True); cmds=[("uci","uciok"),("setoption name Book value false\nsetoption name Hash value 64\nisready","readyok"),("position startpos\ngo depth 13","bestmove"),("position fen r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1\ngo depth 12","bestmove"),("position fen 8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1\ngo depth 15","bestmove"),("position fen r4rk1/1pp1qppp/p1np1n2/2b1p1B1/2B1P1b1/P1NP1N2/1PP1QPPP/R4RK1 w - - 0 10\ngo depth 13","bestmove"),("setoption name UseNNUE value false\nposition startpos\ngo depth 12","bestmove")]; [ (p.stdin.write(c+"\n"), p.stdin.flush(), next(l for l in p.stdout if l.startswith(w))) for c,w in cmds ]; p.stdin.write("quit\n"); p.stdin.flush(); p.wait()'
	gcc -m64 -O3 -flto=auto -march=native -fprofile-use -fprofile-correction -Wall -Wextra -std=c11 -pthread -o marty_uci_x64 $(SRCS)
	rm -f *.gcda *.gcno

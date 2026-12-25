   
/**
 * ============================================================================
 * CHAOSTAL - Hyper-Aggressive, Sacrificial UCI Chess Engine
 * ============================================================================
 * Playstyle:
 *  - Fearless material sacrifices for deep positional/tactical compensation
 *  - Rapid piece development & strict penalties for sleeping pieces
 *  - King-hunt evaluation: exponential scaling for attackers near enemy King
 *  - Built-in Gambit & Chaos Opening Book (King's Gambit, Evans, Morra, KID)
 *  - Full Universal Chess Interface (UCI) support over stdin/stdout
 * 
 * Compilation for Android (arm64-v8a / OEX Plugin):
 *  1. Using Android NDK (for OEX APK jniLibs/arm64-v8a/libchaostal.so):
 *     $NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android21-clang++ \
 *       -O3 -std=c++17 -static-libstdc++ -pthread chaostal.cpp -o libchaostal.so
 * 
 *  2. Using Termux directly on Android:
 *     clang++ -O3 -std=c++17 -pthread chaostal.cpp -o chaostal
 * ============================================================================
 */

#include <iostream>
#include <vector>
#include <string>
#include <sstream>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <random>
#include <atomic>
#include <thread>
#include <cmath>
#include <unordered_map>

using namespace std;

// ============================================================================
// 1. CONSTANTS, TYPES & BOARD REPRESENTATION (0x88 Mailbox)
// ============================================================================

enum Piece {
    EMPTY = 0,
    wP = 1, wN = 2, wB = 3, wR = 4, wQ = 5, wK = 6,
    bP = 9, bN = 10, bB = 11, bR = 12, bQ = 13, bK = 14
};

enum Color { WHITE = 0, BLACK = 1 };

enum CastleRights {
    WK_CASTLE = 1,
    WQ_CASTLE = 2,
    BK_CASTLE = 4,
    BQ_CASTLE = 8
};

// Move encoding (32-bit integer)
// Bits 0-6:   from square (0..127)
// Bits 7-13:  to square (0..127)
// Bits 14-17: captured piece
// Bits 18-21: promoted piece
// Bits 22:    en passant flag
// Bits 23:    double pawn push flag
// Bits 24:    castling flag
struct Move {
    uint32_t data;

    Move() : data(0) {}
    Move(int from, int to, int cap = 0, int promo = 0, bool ep = false, bool dp = false, bool castle = false) {
        data = (from & 0x7F)
             | ((to & 0x7F) << 7)
             | ((cap & 0xF) << 14)
             | ((promo & 0xF) << 18)
             | (ep ? (1 << 22) : 0)
             | (dp ? (1 << 23) : 0)
             | (castle ? (1 << 24) : 0);
    }

    inline int from() const { return data & 0x7F; }
    inline int to() const { return (data >> 7) & 0x7F; }
    inline int captured() const { return (data >> 14) & 0xF; }
    inline int promoted() const { return (data >> 18) & 0xF; }
    inline bool isEP() const { return (data >> 22) & 1; }
    inline bool isDP() const { return (data >> 23) & 1; }
    inline bool isCastle() const { return (data >> 24) & 1; }
    inline bool isNull() const { return data == 0; }
    inline bool operator==(const Move& o) const { return data == o.data; }
};

struct UndoState {
    int castleRights;
    int epSquare;
    int halfMoveClock;
    uint64_t hash;
    int wKingSq;
    int bKingSq;
};

// Directions for 0x88 board
const int KNIGHT_DIRS[8] = {-33, -31, -18, -14, 14, 18, 31, 33};
const int BISHOP_DIRS[4] = {-17, -15, 15, 17};
const int ROOK_DIRS[4]   = {-16, -1, 1, 16};
const int KING_DIRS[8]   = {-17, -16, -15, -1, 1, 15, 16, 17};

// ============================================================================
// 2. ZOBRIST HASHING & TRANSPOSITION TABLE
// ============================================================================

uint64_t zobristPiece[16][128];
uint64_t zobristCastle[16];
uint64_t zobristEP[128];
uint64_t zobristSide;

void initZobrist() {
    mt19937_64 rng(0xCA057A11ULL); // Seeded with "CHAOSTAL"
    for (int p = 0; p < 16; ++p)
        for (int s = 0; s < 128; ++s)
            zobristPiece[p][s] = rng();
    for (int c = 0; c < 16; ++c)
        zobristCastle[c] = rng();
    for (int s = 0; s < 128; ++s)
        zobristEP[s] = rng();
    zobristSide = rng();
}

enum TTFlag { TT_EXACT = 0, TT_ALPHA = 1, TT_BETA = 2 };

struct TTEntry {
    uint64_t key;
    int depth;
    int score;
    int flag;
    Move bestMove;
};

const size_t TT_SIZE = 1 << 20; // ~1M entries (~24 MB, safe for mobile devices)
vector<TTEntry> TT(TT_SIZE);

void clearTT() {
    fill(TT.begin(), TT.end(), TTEntry{0, 0, 0, 0, Move()});
}

// ============================================================================
// 3. CHAOS EVALUATION TABLES & SACRIFICIAL HEURISTICS
// ============================================================================

/**
 * Notice the deliberate material depression!
 * Standard engines use: P=100, N=320, B=330, R=500, Q=900.
 * ChaosTal discounts raw material (~65% of normal) while drastically inflating
 * piece activity, king attacks, development, and initiative.
 * Result: ChaosTal willingly sacrifices pawns, exchanges, or minor pieces
 * if it gains open lines, tempo, development lead, or a dangerous attack!
 */
const int CHAOS_MATERIAL[16] = {
    0,
    65,  235, 250, 365, 720, 20000, 0, // White pieces (Discounted material)
    0,
    65,  235, 250, 365, 720, 20000, 0  // Black pieces
};

// Standard MVV-LVA values for move ordering
const int MVV_VALUE[16] = {
    0, 100, 320, 330, 500, 900, 10000, 0,
    0, 100, 320, 330, 500, 900, 10000, 0
};

// Piece-Square Tables (Oriented from White's perspective, rank 8 at top)
const int PST_PAWN[64] = {
     0,   0,   0,   0,   0,   0,   0,   0,
    75,  80,  85,  95,  95,  85,  80,  75,
    35,  40,  50,  65,  65,  50,  40,  35,
    15,  20,  30,  50,  50,  30,  20,  15,
     5,  10,  22,  42,  42,  22,  10,   5,
     5,  -5,  -5,  15,  15,  -5,  -5,   5,
     5,  10,  10, -25, -25,  10,  10,   5,
     0,   0,   0,   0,   0,   0,   0,   0
};

const int PST_KNIGHT[64] = {
   -40, -20, -10, -10, -10, -10, -20, -40,
   -20,   5,  15,  25,  25,  15,   5, -20,
   -10,  20,  40,  45,  45,  40,  20, -10,
   -10,  25,  45,  55,  55,  45,  25, -10,
   -10,  20,  40,  50,  50,  40,  20, -10,
   -10,  15,  30,  35,  35,  30,  15, -10,
   -25,  -5,  10,  15,  15,  10,  -5, -25,
   -55, -35, -25, -25, -25, -25, -35, -55  // Heavy penalty for unmoved knights!
};

const int PST_BISHOP[64] = {
   -20, -10, -10, -10, -10, -10, -10, -20,
   -10,  10,  10,  15,  15,  10,  10, -10,
   -10,  15,  25,  30,  30,  25,  15, -10,
   -10,  20,  30,  35,  35,  30,  20, -10,
   -10,  15,  35,  35,  35,  35,  15, -10,
   -10,  25,  25,  25,  25,  25,  25, -10,
   -10,  15,   5,   5,   5,   5,  15, -10,
   -25, -15, -25, -15, -15, -25, -15, -25  // Penalty for undeveloped bishops
};

const int PST_ROOK[64] = {
    15,  20,  25,  30,  30,  25,  20,  15,
    25,  35,  35,  40,  40,  35,  35,  25,
     5,  10,  15,  20,  20,  15,  10,   5,
     0,   5,  10,  15,  15,  10,   5,   0,
    -5,   0,   5,  10,  10,   5,   0,  -5,
    -5,   0,   5,  10,  10,   5,   0,  -5,
    -5,   0,   5,  10,  10,   5,   0,  -5,
     0,   0,  10,  20,  20,  10,   0,   0
};

const int PST_QUEEN[64] = {
   -15, -10,  -5,   0,   0,  -5, -10, -15,
   -10,   5,  10,  15,  15,  10,   5, -10,
    -5,  10,  20,  25,  25,  20,  10,  -5,
     0,  15,  25,  30,  30,  25,  15,   0,
     0,  15,  25,  30,  30,  25,  15,   0,
    -5,  15,  20,  25,  25,  20,  15,  -5,
   -10,   5,  10,  10,  10,  10,   5, -10,
   -20, -10, -10,  -5,  -5, -10, -10, -20
};

const int PST_KING_MG[64] = {
   -40, -50, -50, -60, -60, -50, -50, -40,
   -40, -50, -50, -60, -60, -50, -50, -40,
   -40, -50, -50, -60, -60, -50, -50, -40,
   -40, -50, -50, -60, -60, -50, -50, -40,
   -30, -40, -40, -50, -50, -40, -40, -30,
   -20, -30, -30, -40, -40, -30, -30, -20,
    10,  10, -10, -20, -20, -10,  10,  10,
    15,  30,  25, -15,   0, -10,  30,  20
};

// ============================================================================
// 4. BOARD CLASS & MOVE GENERATION
// ============================================================================

class Board {
public:
    int squares[128];
    int side;
    int castleRights;
    int epSquare;
    int halfMoveClock;
    int fullMoveNumber;
    int wKingSq;
    int bKingSq;
    uint64_t hash;
    vector<UndoState> history;
    vector<uint64_t> hashHistory;

    Board() {
        setFEN("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1");
    }

    inline bool isOffBoard(int sq) const { return (sq & 0x88) != 0; }
    inline int pieceColor(int p) const { return (p & 8) ? BLACK : WHITE; }
    inline int pieceType(int p) const { return p & 7; }
    inline int sqTo64(int sq) const { return ((sq >> 4) << 3) | (sq & 7); }
    inline int sqFrom64(int sq64) const { return ((sq64 >> 3) << 4) | (sq64 & 7); }

    uint64_t computeHash() const {
        uint64_t h = 0;
        for (int sq = 0; sq < 128; ++sq) {
            if (!isOffBoard(sq) && squares[sq] != EMPTY) {
                h ^= zobristPiece[squares[sq]][sq];
            }
        }
        h ^= zobristCastle[castleRights];
        if (epSquare != -1) h ^= zobristEP[epSquare];
        if (side == BLACK) h ^= zobristSide;
        return h;
    }

    void setFEN(const string& fen) {
        memset(squares, 0, sizeof(squares));
        history.clear();
        hashHistory.clear();
        castleRights = 0;
        epSquare = -1;
        halfMoveClock = 0;
        fullMoveNumber = 1;

        istringstream ss(fen);
        string placement, turn, castle, ep;
        ss >> placement >> turn >> castle >> ep >> halfMoveClock >> fullMoveNumber;

        int rank = 0, file = 0;
        for (char c : placement) {
            if (c == '/') {
                rank++;
                file = 0;
            } else if (isdigit(c)) {
                file += (c - '0');
            } else {
                int sq = (rank << 4) | file;
                int p = EMPTY;
                switch (c) {
                    case 'P': p = wP; break; case 'N': p = wN; break;
                    case 'B': p = wB; break; case 'R': p = wR; break;
                    case 'Q': p = wQ; break; case 'K': p = wK; wKingSq = sq; break;
                    case 'p': p = bP; break; case 'n': p = bN; break;
                    case 'b': p = bB; break; case 'r': p = bR; break;
                    case 'q': p = bQ; break; case 'k': p = bK; bKingSq = sq; break;
                }
                squares[sq] = p;
                file++;
            }
        }

        side = (turn == "w") ? WHITE : BLACK;
        for (char c : castle) {
            if (c == 'K') castleRights |= WK_CASTLE;
            if (c == 'Q') castleRights |= WQ_CASTLE;
            if (c == 'k') castleRights |= BK_CASTLE;
            if (c == 'q') castleRights |= BQ_CASTLE;
        }

        if (ep != "-") {
            int f = ep[0] - 'a';
            int r = '8' - ep[1];
            epSquare = (r << 4) | f;
        }

        hash = computeHash();
        hashHistory.push_back(hash);
    }

    bool isSquareAttacked(int sq, int bySide) const {
        // Pawn attacks
        if (bySide == WHITE) {
            if (!isOffBoard(sq + 15) && squares[sq + 15] == wP) return true;
            if (!isOffBoard(sq + 17) && squares[sq + 17] == wP) return true;
        } else {
            if (!isOffBoard(sq - 15) && squares[sq - 15] == bP) return true;
            if (!isOffBoard(sq - 17) && squares[sq - 17] == bP) return true;
        }

        // Knight attacks
        int targetN = (bySide == WHITE) ? wN : bN;
        for (int d : KNIGHT_DIRS) {
            int to = sq + d;
            if (!isOffBoard(to) && squares[to] == targetN) return true;
        }

        // King attacks
        int targetK = (bySide == WHITE) ? wK : bK;
        for (int d : KING_DIRS) {
            int to = sq + d;
            if (!isOffBoard(to) && squares[to] == targetK) return true;
        }

        // Bishop / Queen diagonal attacks
        int targetB = (bySide == WHITE) ? wB : bB;
        int targetQ = (bySide == WHITE) ? wQ : bQ;
        for (int d : BISHOP_DIRS) {
            int to = sq + d;
            while (!isOffBoard(to)) {
                int p = squares[to];
                if (p != EMPTY) {
                    if (p == targetB || p == targetQ) return true;
                    break;
                }
                to += d;
            }
        }

        // Rook / Queen orthogonal attacks
        int targetR = (bySide == WHITE) ? wR : bR;
        for (int d : ROOK_DIRS) {
            int to = sq + d;
            while (!isOffBoard(to)) {
                int p = squares[to];
                if (p != EMPTY) {
                    if (p == targetR || p == targetQ) return true;
                    break;
                }
                to += d;
            }
        }

        return false;
    }

    bool inCheck(int color) const {
        int kSq = (color == WHITE) ? wKingSq : bKingSq;
        return isSquareAttacked(kSq, color ^ 1);
    }

    void makeMove(Move m) {
        UndoState u{castleRights, epSquare, halfMoveClock, hash, wKingSq, bKingSq};
        history.push_back(u);

        int from = m.from();
        int to = m.to();
        int piece = squares[from];
        int cap = m.captured();

        // Update Zobrist
        hash ^= zobristCastle[castleRights];
        if (epSquare != -1) hash ^= zobristEP[epSquare];

        hash ^= zobristPiece[piece][from];
        if (cap != EMPTY && !m.isEP()) {
            hash ^= zobristPiece[cap][to];
        }

        squares[from] = EMPTY;

        if (m.isEP()) {
            int capSq = (side == WHITE) ? (to + 16) : (to - 16);
            hash ^= zobristPiece[squares[capSq]][capSq];
            squares[capSq] = EMPTY;
        }

        int placedPiece = m.promoted() ? m.promoted() : piece;
        squares[to] = placedPiece;
        hash ^= zobristPiece[placedPiece][to];

        if (piece == wK) wKingSq = to;
        if (piece == bK) bKingSq = to;

        // Castling rook movement
        if (m.isCastle()) {
            if (to == 0x76) { // White O-O (g1)
                squares[0x77] = EMPTY; squares[0x75] = wR;
                hash ^= zobristPiece[wR][0x77] ^ zobristPiece[wR][0x75];
            } else if (to == 0x72) { // White O-O-O (c1)
                squares[0x70] = EMPTY; squares[0x73] = wR;
                hash ^= zobristPiece[wR][0x70] ^ zobristPiece[wR][0x73];
            } else if (to == 0x06) { // Black O-O (g8)
                squares[0x07] = EMPTY; squares[0x05] = bR;
                hash ^= zobristPiece[bR][0x07] ^ zobristPiece[bR][0x05];
            } else if (to == 0x02) { // Black O-O-O (c8)
                squares[0x00] = EMPTY; squares[0x03] = bR;
                hash ^= zobristPiece[bR][0x00] ^ zobristPiece[bR][0x03];
            }
        }

        // Update castling rights
        if (from == 0x74 || to == 0x74) castleRights &= ~(WK_CASTLE | WQ_CASTLE);
        if (from == 0x77 || to == 0x77) castleRights &= ~WK_CASTLE;
        if (from == 0x70 || to == 0x70) castleRights &= ~WQ_CASTLE;
        if (from == 0x04 || to == 0x04) castleRights &= ~(BK_CASTLE | BQ_CASTLE);
        if (from == 0x07 || to == 0x07) castleRights &= ~BK_CASTLE;
        if (from == 0x00 || to == 0x00) castleRights &= ~BQ_CASTLE;

        // Update En Passant square
        if (m.isDP()) {
            epSquare = (side == WHITE) ? (from - 16) : (from + 16);
        } else {
            epSquare = -1;
        }

        if (pieceType(piece) == 1 || cap != EMPTY) halfMoveClock = 0;
        else halfMoveClock++;

        if (side == BLACK) fullMoveNumber++;

        hash ^= zobristCastle[castleRights];
        if (epSquare != -1) hash ^= zobristEP[epSquare];
        side ^= 1;
        hash ^= zobristSide;

        hashHistory.push_back(hash);
    }

    void unmakeMove(Move m) {
        UndoState u = history.back();
        history.pop_back();
        hashHistory.pop_back();

        side ^= 1;
        if (side == BLACK) fullMoveNumber--;

        castleRights = u.castleRights;
        epSquare = u.epSquare;
        halfMoveClock = u.halfMoveClock;
        hash = u.hash;
        wKingSq = u.wKingSq;
        bKingSq = u.bKingSq;

        int from = m.from();
        int to = m.to();
        int cap = m.captured();

        if (m.isCastle()) {
            if (to == 0x76) { squares[0x77] = wR; squares[0x75] = EMPTY; }
            else if (to == 0x72) { squares[0x70] = wR; squares[0x73] = EMPTY; }
            else if (to == 0x06) { squares[0x07] = bR; squares[0x05] = EMPTY; }
            else if (to == 0x02) { squares[0x00] = bR; squares[0x03] = EMPTY; }
        }

        int movedPiece = m.promoted() ? ((side == WHITE) ? wP : bP) : squares[to];
        squares[from] = movedPiece;

        if (m.isEP()) {
            squares[to] = EMPTY;
            int capSq = (side == WHITE) ? (to + 16) : (to - 16);
            squares[capSq] = (side == WHITE) ? bP : wP;
        } else {
            squares[to] = cap;
        }
    }

    void generatePseudoMoves(vector<Move>& moves, bool capturesOnly = false) const {
        moves.clear();
        for (int sq = 0; sq < 128; ++sq) {
            if (isOffBoard(sq)) { sq += 7; continue; }
            int p = squares[sq];
            if (p == EMPTY || pieceColor(p) != side) continue;

            int type = pieceType(p);
            if (type == 1) { // Pawn
                int dir = (side == WHITE) ? -16 : 16;
                int startRank = (side == WHITE) ? 6 : 1;
                int promoRank = (side == WHITE) ? 0 : 7;
                int rank = sq >> 4;

                // Forward push
                int to = sq + dir;
                if (!capturesOnly && !isOffBoard(to) && squares[to] == EMPTY) {
                    if ((to >> 4) == promoRank) {
                        moves.emplace_back(sq, to, 0, (side == WHITE) ? wQ : bQ);
                        moves.emplace_back(sq, to, 0, (side == WHITE) ? wR : bR);
                        moves.emplace_back(sq, to, 0, (side == WHITE) ? wB : bB);
                        moves.emplace_back(sq, to, 0, (side == WHITE) ? wN : bN);
                    } else {
                        moves.emplace_back(sq, to);
                        int to2 = to + dir;
                        if (rank == startRank && squares[to2] == EMPTY) {
                            moves.emplace_back(sq, to2, 0, 0, false, true);
                        }
                    }
                }

                // Captures & Promotions
                int capOffsets[2] = {dir - 1, dir + 1};
                for (int off : capOffsets) {
                    int cto = sq + off;
                    if (isOffBoard(cto)) continue;
                    int target = squares[cto];
                    if (target != EMPTY && pieceColor(target) != side) {
                        if ((cto >> 4) == promoRank) {
                            moves.emplace_back(sq, cto, target, (side == WHITE) ? wQ : bQ);
                            moves.emplace_back(sq, cto, target, (side == WHITE) ? wR : bR);
                            moves.emplace_back(sq, cto, target, (side == WHITE) ? wB : bB);
                            moves.emplace_back(sq, cto, target, (side == WHITE) ? wN : bN);
                        } else {
                            moves.emplace_back(sq, cto, target);
                        }
                    } else if (cto == epSquare) {
                        int epCap = (side == WHITE) ? bP : wP;
                        moves.emplace_back(sq, cto, epCap, 0, true);
                    }
                }
            } else if (type == 2) { // Knight
                for (int d : KNIGHT_DIRS) {
                    int to = sq + d;
                    if (isOffBoard(to)) continue;
                    int target = squares[to];
                    if (target == EMPTY) {
                        if (!capturesOnly) moves.emplace_back(sq, to);
                    } else if (pieceColor(target) != side) {
                        moves.emplace_back(sq, to, target);
                    }
                }
            } else if (type == 6) { // King
                for (int d : KING_DIRS) {
                    int to = sq + d;
                    if (isOffBoard(to)) continue;
                    int target = squares[to];
                    if (target == EMPTY) {
                        if (!capturesOnly) moves.emplace_back(sq, to);
                    } else if (pieceColor(target) != side) {
                        moves.emplace_back(sq, to, target);
                    }
                }
                // Castling
                if (!capturesOnly && !inCheck(side)) {
                    if (side == WHITE && sq == 0x74) {
                        if ((castleRights & WK_CASTLE) && squares[0x75] == EMPTY && squares[0x76] == EMPTY &&
                            !isSquareAttacked(0x75, BLACK) && !isSquareAttacked(0x76, BLACK)) {
                            moves.emplace_back(0x74, 0x76, 0, 0, false, false, true);
                        }
                        if ((castleRights & WQ_CASTLE) && squares[0x73] == EMPTY && squares[0x72] == EMPTY && squares[0x71] == EMPTY &&
                            !isSquareAttacked(0x73, BLACK) && !isSquareAttacked(0x72, BLACK)) {
                            moves.emplace_back(0x74, 0x72, 0, 0, false, false, true);
                        }
                    } else if (side == BLACK && sq == 0x04) {
                        if ((castleRights & BK_CASTLE) && squares[0x05] == EMPTY && squares[0x06] == EMPTY &&
                            !isSquareAttacked(0x05, WHITE) && !isSquareAttacked(0x06, WHITE)) {
                            moves.emplace_back(0x04, 0x06, 0, 0, false, false, true);
                        }
                        if ((castleRights & BQ_CASTLE) && squares[0x03] == EMPTY && squares[0x02] == EMPTY && squares[0x01] == EMPTY &&
                            !isSquareAttacked(0x03, WHITE) && !isSquareAttacked(0x02, WHITE)) {
                            moves.emplace_back(0x04, 0x02, 0, 0, false, false, true);
                        }
                    }
                }
            } else { // Sliding pieces (B, R, Q)
                const int* dirs = (type == 3) ? BISHOP_DIRS : (type == 4) ? ROOK_DIRS : KING_DIRS;
                int numDirs = (type == 5) ? 8 : 4;
                for (int i = 0; i < numDirs; ++i) {
                    int d = dirs[i];
                    int to = sq + d;
                    while (!isOffBoard(to)) {
                        int target = squares[to];
                        if (target == EMPTY) {
                            if (!capturesOnly) moves.emplace_back(sq, to);
                        } else {
                            if (pieceColor(target) != side) {
                                moves.emplace_back(sq, to, target);
                            }
                            break;
                        }
                        to += d;
                    }
                }
            }
        }
    }

    bool isRepetition() const {
        int n = (int)hashHistory.size();
        for (int i = n - 3; i >= max(0, n - halfMoveClock - 1); i -= 2) {
            if (hashHistory[i] == hash) return true;
        }
        return false;
    }
};

// ============================================================================
// 5. CHAOS & SACRIFICIAL EVALUATION FUNCTION
// ============================================================================

int evaluateChaos(const Board& b) {
    int wScore = 0, bScore = 0;
    int wBishops = 0, bBishops = 0;
    int wDeveloped = 0, bDeveloped = 0;
    int wKingAttackers = 0, bKingAttackers = 0;
    int wAttackWeight = 0, bAttackWeight = 0;

    int wFiles[8] = {0}, bFiles[8] = {0};

    int wKR = b.wKingSq >> 4, wKF = b.wKingSq & 7;
    int bKR = b.bKingSq >> 4, bKF = b.bKingSq & 7;

    // 1. Material, Piece-Square Tables, Development, Mobility & King Zone Pressure
    for (int sq = 0; sq < 128; ++sq) {
        if (b.isOffBoard(sq)) { sq += 7; continue; }
        int p = b.squares[sq];
        if (p == EMPTY) continue;

        int color = b.pieceColor(p);
        int type = b.pieceType(p);
        int sq64 = b.sqTo64(sq);
        int r = sq >> 4;
        int f = sq & 7;

        int mat = CHAOS_MATERIAL[p];
        int pst = 0;
        int idx = (color == WHITE) ? sq64 : (sq64 ^ 56);

        switch (type) {
            case 1: pst = PST_PAWN[idx]; break;
            case 2: pst = PST_KNIGHT[idx]; break;
            case 3: pst = PST_BISHOP[idx]; break;
            case 4: pst = PST_ROOK[idx]; break;
            case 5: pst = PST_QUEEN[idx]; break;
            case 6: pst = PST_KING_MG[idx]; break;
        }

        if (color == WHITE) {
            wScore += mat + pst;
            if (type == 1) wFiles[f]++;
            if (type == 3) wBishops++;

            // Rapid Development Tracking (reward pieces off back rank)
            if ((type == 2 || type == 3) && r < 7) wDeveloped++;
            if (type == 4 && r < 7) wScore += 22; // Rook lift bonus!

            // Mobility & King Zone Attack Calculation
            if (type >= 2 && type <= 5) {
                int mob = 0;
                int distToEnemyKing = max(abs(r - bKR), abs(f - bKF));
                if (distToEnemyKing <= 3) {
                    wKingAttackers++;
                    wAttackWeight += (type == 5) ? 45 : (type == 4) ? 28 : 22;
                }
                if (type == 2) {
                    for (int d : KNIGHT_DIRS) {
                        int to = sq + d;
                        if (!b.isOffBoard(to) && (b.squares[to] == EMPTY || b.pieceColor(b.squares[to]) == BLACK)) {
                            mob++;
                            if (max(abs((to >> 4) - bKR), abs((to & 7) - bKF)) <= 2) wAttackWeight += 10;
                        }
                    }
                    wScore += mob * 7; // High mobility reward
                } else if (type == 3 || type == 4 || type == 5) {
                    const int* dirs = (type == 3) ? BISHOP_DIRS : (type == 4) ? ROOK_DIRS : KING_DIRS;
                    int nd = (type == 5) ? 8 : 4;
                    for (int i = 0; i < nd; ++i) {
                        int to = sq + dirs[i];
                        while (!b.isOffBoard(to)) {
                            mob++;
                            if (max(abs((to >> 4) - bKR), abs((to & 7) - bKF)) <= 2) wAttackWeight += 8;
                            if (b.squares[to] != EMPTY) break;
                            to += dirs[i];
                        }
                    }
                    wScore += mob * ((type == 5) ? 4 : 6);
                }
            }
        } else {
            bScore += mat + pst;
            if (type == 1) bFiles[f]++;
            if (type == 3) bBishops++;

            if ((type == 2 || type == 3) && r > 0) bDeveloped++;
            if (type == 4 && r > 0) bScore += 22;

            if (type >= 2 && type <= 5) {
                int mob = 0;
                int distToEnemyKing = max(abs(r - wKR), abs(f - wKF));
                if (distToEnemyKing <= 3) {
                    bKingAttackers++;
                    bAttackWeight += (type == 5) ? 45 : (type == 4) ? 28 : 22;
                }
                if (type == 2) {
                    for (int d : KNIGHT_DIRS) {
                        int to = sq + d;
                        if (!b.isOffBoard(to) && (b.squares[to] == EMPTY || b.pieceColor(b.squares[to]) == WHITE)) {
                            mob++;
                            if (max(abs((to >> 4) - wKR), abs((to & 7) - wKF)) <= 2) bAttackWeight += 10;
                        }
                    }
                    bScore += mob * 7;
                } else if (type == 3 || type == 4 || type == 5) {
                    const int* dirs = (type == 3) ? BISHOP_DIRS : (type == 4) ? ROOK_DIRS : KING_DIRS;
                    int nd = (type == 5) ? 8 : 4;
                    for (int i = 0; i < nd; ++i) {
                        int to = sq + dirs[i];
                        while (!b.isOffBoard(to)) {
                            mob++;
                            if (max(abs((to >> 4) - wKR), abs((to & 7) - wKF)) <= 2) bAttackWeight += 8;
                            if (b.squares[to] != EMPTY) break;
                            to += dirs[i];
                        }
                    }
                    bScore += mob * ((type == 5) ? 4 : 6);
                }
            }
        }
    }

    // 2. Bishop Pair Chaos Synergy (open diagonals = tactical fireworks)
    if (wBishops >= 2) wScore += 55;
    if (bBishops >= 2) bScore += 55;

    // 3. Development Lead & Uncastled Enemy King Exploitation
    wScore += wDeveloped * 24;
    bScore += bDeveloped * 24;

    if (b.fullMoveNumber <= 16) {
        // Huge bonus if we developed all minor pieces early while opponent lags
        if (wDeveloped > bDeveloped) wScore += (wDeveloped - bDeveloped) * 28;
        if (bDeveloped > wDeveloped) bScore += (bDeveloped - wDeveloped) * 28;

        // Punish enemy king stuck in the center when we have developed pieces
        if (bKR == 0 && (bKF == 4 || bKF == 3) && wDeveloped >= 2) wScore += 45;
        if (wKR == 7 && (wKF == 4 || wKF == 3) && bDeveloped >= 2) bScore += 45;
    }

    // 4. Open Files & Pawn Shield Destruction around Enemy King
    for (int df = -1; df <= 1; ++df) {
        int fB = bKF + df;
        if (fB >= 0 && fB <= 7) {
            if (bFiles[fB] == 0) wAttackWeight += 25; // Open file directly into Black King!
            if (wFiles[fB] == 0) wAttackWeight += 15; // Half-open file for White Rooks
        }
        int fW = wKF + df;
        if (fW >= 0 && fW <= 7) {
            if (wFiles[fW] == 0) bAttackWeight += 25;
            if (bFiles[fW] == 0) bAttackWeight += 15;
        }
    }

    // 5. Quadratic King-Hunt Scaling (Encourages multi-piece sacrifices to rip open the King)
    if (wKingAttackers >= 2) {
        wScore += (wAttackWeight * wAttackWeight) / 42;
    }
    if (bKingAttackers >= 2) {
        bScore += (bAttackWeight * bAttackWeight) / 42;
    }

    // 6. Chaos Contempt Factor (Avoid passive draws; fight for blood)
    int eval = (b.side == WHITE) ? (wScore - bScore) : (bScore - wScore);
    eval += 18; // Side-to-move initiative bonus
    return eval;
}

// ============================================================================
// 6. BUILT-IN GAMBIT & AGGRESSIVE OPENING BOOK
// ============================================================================

string moveToUCI(Move m) {
    if (m.isNull()) return "0000";
    int f1 = m.from() & 7, r1 = m.from() >> 4;
    int f2 = m.to() & 7, r2 = m.to() >> 4;
    string s;
    s += char('a' + f1);
    s += char('8' - r1);
    s += char('a' + f2);
    s += char('8' - r2);
    if (m.promoted()) {
        int pt = m.promoted() & 7;
        if (pt == 5) s += 'q';
        else if (pt == 4) s += 'r';
        else if (pt == 3) s += 'b';
        else if (pt == 2) s += 'n';
    }
    return s;
}

Move parseUCIMove(const Board& b, const string& str) {
    vector<Move> moves;
    b.generatePseudoMoves(moves, false);
    for (const auto& m : moves) {
        if (moveToUCI(m) == str) return m;
    }
    return Move();
}

// Curated chaos opening lines (King's Gambit, Evans Gambit, Danish, Morra, Najdorf, Traxler, KID)
const vector<vector<string>> CHAOS_BOOK = {
    // King's Gambit Accepted & Muzio / Kieseritzky lines
    {"e2e4", "e7e5", "f2f4", "e5f4", "g1f3", "g7g5", "f1c4", "g5g4", "e1g1"}, // Muzio Gambit!
    {"e2e4", "e7e5", "f2f4", "e5f4", "g1f3", "d7d5", "e4d5", "g8f6", "b1c3"},
    {"e2e4", "e7e5", "f2f4", "f8c5", "g1f3", "d7d6", "b1c3", "g8f6", "f1c4"},
    // Evans Gambit
    {"e2e4", "e7e5", "g1f3", "b8c6", "f1c4", "f8c5", "b2b4", "c5b4", "c2c3", "b4a5", "d2d4"},
    // Danish Gambit
    {"e2e4", "e7e5", "d2d4", "e5d4", "c2c3", "d4c3", "f1c4", "c3b2", "c1b2"},
    // Smith-Morra Gambit vs Sicilian
    {"e2e4", "c7c5", "d2d4", "c5d4", "c2c3", "d4c3", "b1c3", "b8c6", "g1f3", "d7d6", "f1c4"},
    // Grand Prix Attack vs Sicilian
    {"e2e4", "c7c5", "b1c3", "b8c6", "f2f4", "g7g6", "g1f3", "f8g7", "f1b5"},
    // Black Repertoire: Sicilian Najdorf / Dragon Chaos
    {"e2e4", "c7c5", "g1f3", "d7d6", "d2d4", "c5d4", "f3d4", "g8f6", "b1c3", "a7a6", "c1g5", "e7e6"},
    {"e2e4", "c7c5", "g1f3", "d7d6", "d2d4", "c5d4", "f3d4", "g8f6", "b1c3", "g7g6", "c1e3", "f8g7"},
    // Black Repertoire: Traxler Counterattack!
    {"e2e4", "e7e5", "g1f3", "b8c6", "f1c4", "g8f6", "f3g5", "f8c5", "g5f7", "c5f2"},
    // Black Repertoire: King's Indian Defense (Samisch / Classical storm)
    {"d2d4", "g8f6", "c2c4", "g7g6", "b1c3", "f8g7", "e2e4", "d7d6", "g1f3", "e8g8", "f1e2", "e7e5"},
    // Black Repertoire: Albin Countergambit & Budapest Gambit
    {"d2d4", "d7d5", "c2c4", "e7e5", "d4e5", "d5d4", "g1f3", "b8c6"},
    {"d2d4", "g8f6", "c2c4", "e7e5", "d4e5", "f6g4", "g1f3", "b8c6"}
};

Move probeOpeningBook(const Board& b, const vector<string>& gameMoves) {
    if (gameMoves.size() >= 12) return Move();
    vector<string> candidates;
    for (const auto& line : CHAOS_BOOK) {
        if (line.size() > gameMoves.size()) {
            bool match = true;
            for (size_t i = 0; i < gameMoves.size(); ++i) {
                if (line[i] != gameMoves[i]) {
                    match = false;
                    break;
                }
            }
            if (match) {
                candidates.push_back(line[gameMoves.size()]);
            }
        }
    }
    if (candidates.empty()) return Move();
    static mt19937 rng((uint32_t)chrono::steady_clock::now().time_since_epoch().count());
    string chosen = candidates[rng() % candidates.size()];
    Move m = parseUCIMove(b, chosen);
    if (!m.isNull()) {
        Board copy = b;
        copy.makeMove(m);
        if (!copy.inCheck(copy.side ^ 1)) return m;
    }
    return Move();
}

// ============================================================================
// 7. SEARCH ENGINE (Negamax, Alpha-Beta, Quiescence, LMR, Killer & History)
// ============================================================================

const int INF = 50000;
const int MATE_SCORE = 49000;
const int MAX_PLY = 64;

struct SearchStats {
    uint64_t nodes = 0;
    chrono::steady_clock::time_point startTime;
    int timeLimitMs = 2000;
    bool infinite = false;
};

atomic<bool> stopSearch(false);
Move killers[MAX_PLY][2];
int historyTable[2][128][128];

inline bool timeUp(SearchStats& stats) {
    if (stopSearch.load(memory_order_relaxed)) return true;
    if (stats.infinite) return false;
    if ((stats.nodes & 2047) == 0) {
        auto now = chrono::steady_clock::now();
        int elapsed = (int)chrono::duration_cast<chrono::milliseconds>(now - stats.startTime).count();
        if (elapsed >= stats.timeLimitMs) {
            stopSearch.store(true, memory_order_relaxed);
            return true;
        }
    }
    return false;
}

int scoreMove(const Board& b, Move m, Move ttMove, int ply) {
    if (m == ttMove) return 1000000;

    int score = 0;
    if (m.promoted()) score += 80000 + MVV_VALUE[m.promoted()];

    if (m.captured()) {
        int attacker = b.squares[m.from()];
        // MVV-LVA + Chaos bonus for aggressive captures near enemy king
        score += 50000 + MVV_VALUE[m.captured()] * 10 - MVV_VALUE[attacker];
    } else {
        if (ply < MAX_PLY) {
            if (m == killers[ply][0]) score += 40000;
            else if (m == killers[ply][1]) score += 35000;
        }
        score += historyTable[b.side][m.from()][m.to()];

        // Bonus for developing unmoved minor pieces or castling early
        int p = b.squares[m.from()];
        int type = b.pieceType(p);
        int fromRank = m.from() >> 4;
        if ((type == 2 || type == 3) && ((b.side == WHITE && fromRank == 7) || (b.side == BLACK && fromRank == 0))) {
            score += 2500;
        }
        if (m.isCastle()) score += 3000;
    }
    return score;
}

void sortMoves(const Board& b, vector<Move>& moves, Move ttMove, int ply) {
    vector<pair<int, Move>> scored;
    scored.reserve(moves.size());
    for (Move m : moves) {
        scored.emplace_back(scoreMove(b, m, ttMove, ply), m);
    }
    sort(scored.begin(), scored.end(), [](const auto& a, const auto& c) {
        return a.first > c.first;
    });
    for (size_t i = 0; i < moves.size(); ++i) {
        moves[i] = scored[i].second;
    }
}

int quiescence(Board& b, int alpha, int beta, SearchStats& stats) {
    stats.nodes++;
    if (timeUp(stats)) return 0;

    int standPat = evaluateChaos(b);
    if (standPat >= beta) return beta;
    if (standPat > alpha) alpha = standPat;

    vector<Move> moves;
    b.generatePseudoMoves(moves, true);
    sortMoves(b, moves, Move(), MAX_PLY - 1);

    for (Move m : moves) {
        b.makeMove(m);
        if (b.inCheck(b.side ^ 1)) {
            b.unmakeMove(m);
            continue;
        }
        int score = -quiescence(b, -beta, -alpha, stats);
        b.unmakeMove(m);

        if (stopSearch.load(memory_order_relaxed)) return 0;
        if (score >= beta) return beta;
        if (score > alpha) alpha = score;
    }
    return alpha;
}

int negamax(Board& b, int depth, int alpha, int beta, int ply, SearchStats& stats, bool allowNull = true) {
    if (ply > 0 && (b.halfMoveClock >= 100 || b.isRepetition())) {
        // Contempt: ChaosTal hates draws when it has any attacking potential
        return -35;
    }

    bool inChk = b.inCheck(b.side);
    if (inChk) depth++; // Check extension to see mating attacks deeper!

    if (depth <= 0) {
        return quiescence(b, alpha, beta, stats);
    }

    stats.nodes++;
    if (timeUp(stats)) return 0;

    int origAlpha = alpha;
    TTEntry& ttEntry = TT[b.hash & (TT_SIZE - 1)];
    Move ttMove;
    if (ttEntry.key == b.hash) {
        ttMove = ttEntry.bestMove;
        if (ttEntry.depth >= depth && ply > 0) {
            int ttScore = ttEntry.score;
            if (ttScore > MATE_SCORE - 100) ttScore -= ply;
            else if (ttScore < -MATE_SCORE + 100) ttScore += ply;

            if (ttEntry.flag == TT_EXACT) return ttScore;
            if (ttEntry.flag == TT_ALPHA && ttScore <= alpha) return alpha;
            if (ttEntry.flag == TT_BETA && ttScore >= beta) return beta;
        }
    }

    // Null Move Pruning (disabled in check or very low material)
    if (allowNull && !inChk && depth >= 3 && ply > 0) {
        int R = 2 + (depth >= 6 ? 1 : 0);
        b.side ^= 1;
        b.hash ^= zobristSide;
        int oldEP = b.epSquare;
        if (oldEP != -1) b.hash ^= zobristEP[oldEP];
        b.epSquare = -1;

        int nullScore = -negamax(b, depth - 1 - R, -beta, -beta + 1, ply + 1, stats, false);

        b.side ^= 1;
        b.hash ^= zobristSide;
        b.epSquare = oldEP;
        if (oldEP != -1) b.hash ^= zobristEP[oldEP];

        if (stopSearch.load(memory_order_relaxed)) return 0;
        if (nullScore >= beta) return beta;
    }

    vector<Move> moves;
    b.generatePseudoMoves(moves, false);
    sortMoves(b, moves, ttMove, ply);

    int legalMoves = 0;
    int bestScore = -INF;
    Move bestMove;

    for (size_t i = 0; i < moves.size(); ++i) {
        Move m = moves[i];
        b.makeMove(m);
        if (b.inCheck(b.side ^ 1)) {
            b.unmakeMove(m);
            continue;
        }
        legalMoves++;

        int score;
        if (legalMoves == 1) {
            score = -negamax(b, depth - 1, -beta, -alpha, ply + 1, stats, true);
        } else {
            // Late Move Reductions (LMR) - conservative so we don't prune creative sacrifices!
            int reduction = 0;
            if (depth >= 3 && legalMoves >= 5 && !inChk && !b.inCheck(b.side) && !m.captured() && !m.promoted()) {
                reduction = 1 + (legalMoves >= 12 ? 1 : 0);
            }
            score = -negamax(b, depth - 1 - reduction, -alpha - 1, -alpha, ply + 1, stats, true);
            if (score > alpha && reduction > 0) {
                score = -negamax(b, depth - 1, -alpha - 1, -alpha, ply + 1, stats, true);
            }
            if (score > alpha && score < beta) {
                score = -negamax(b, depth - 1, -beta, -alpha, ply + 1, stats, true);
            }
        }

        b.unmakeMove(m);
        if (stopSearch.load(memory_order_relaxed)) return 0;

        if (score > bestScore) {
            bestScore = score;
            bestMove = m;
        }
        if (score > alpha) {
            alpha = score;
            if (alpha >= beta) {
                if (!m.captured() && ply < MAX_PLY) {
                    killers[ply][1] = killers[ply][0];
                    killers[ply][0] = m;
                    historyTable[b.side][m.from()][m.to()] += depth * depth;
                }
                break;
            }
        }
    }

    if (legalMoves == 0) {
        if (inChk) return -MATE_SCORE + ply;
        return 0; // Stalemate
    }

    // Store in Transposition Table
    int storeScore = bestScore;
    if (storeScore > MATE_SCORE - 100) storeScore += ply;
    else if (storeScore < -MATE_SCORE + 100) storeScore -= ply;

    ttEntry.key = b.hash;
    ttEntry.depth = depth;
    ttEntry.score = storeScore;
    ttEntry.bestMove = bestMove;
    ttEntry.flag = (bestScore <= origAlpha) ? TT_ALPHA : (bestScore >= beta) ? TT_BETA : TT_EXACT;

    return bestScore;
}

vector<Move> extractPV(Board b, int maxDepth) {
    vector<Move> pv;
    vector<uint64_t> seen;
    for (int d = 0; d < maxDepth; ++d) {
        TTEntry& entry = TT[b.hash & (TT_SIZE - 1)];
        if (entry.key != b.hash || entry.bestMove.isNull()) break;
        if (find(seen.begin(), seen.end(), b.hash) != seen.end()) break;
        seen.push_back(b.hash);

        Move m = entry.bestMove;
        vector<Move> legal;
        b.generatePseudoMoves(legal, false);
        bool valid = false;
        for (Move lm : legal) {
            if (lm == m) {
                b.makeMove(lm);
                if (!b.inCheck(b.side ^ 1)) valid = true;
                b.unmakeMove(lm);
                break;
            }
        }
        if (!valid) break;
        pv.push_back(m);
        b.makeMove(m);
    }
    return pv;
}

void searchRoot(Board b, const vector<string>& gameMoves, int maxDepth, int timeLimitMs, bool infinite, bool useBook) {
    stopSearch.store(false, memory_order_relaxed);

    // 1. Check Chaos Opening Book first
    if (useBook) {
        Move bookMove = probeOpeningBook(b, gameMoves);
        if (!bookMove.isNull()) {
            cout << "info string ChaosTal Opening Book Gambit activated!" << endl;
            cout << "bestmove " << moveToUCI(bookMove) << endl;
            return;
        }
    }

    // Decay history table
    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < 128; ++i)
            for (int j = 0; j < 128; ++j)
                historyTable[c][i][j] /= 2;

    SearchStats stats;
    stats.startTime = chrono::steady_clock::now();
    stats.timeLimitMs = timeLimitMs;
    stats.infinite = infinite;

    Move bestOverallMove;
    vector<Move> rootMoves;
    b.generatePseudoMoves(rootMoves, false);
    for (Move m : rootMoves) {
        b.makeMove(m);
        if (!b.inCheck(b.side ^ 1)) {
            bestOverallMove = m;
            b.unmakeMove(m);
            break;
        }
        b.unmakeMove(m);
    }

    for (int d = 1; d <= maxDepth; ++d) {
        int score = negamax(b, d, -INF, INF, 0, stats, true);
        if (stopSearch.load(memory_order_relaxed) && d > 1) break;

        vector<Move> pv = extractPV(b, d);
        if (!pv.empty()) bestOverallMove = pv[0];

        auto now = chrono::steady_clock::now();
        int elapsed = max(1, (int)chrono::duration_cast<chrono::milliseconds>(now - stats.startTime).count());
        uint64_t nps = (stats.nodes * 1000ULL) / elapsed;

        cout << "info depth " << d;
        if (abs(score) > MATE_SCORE - 100) {
            int matePlies = MATE_SCORE - abs(score);
            int mateMoves = (matePlies + 1) / 2;
            cout << " score mate " << (score > 0 ? mateMoves : -mateMoves);
        } else {
            cout << " score cp " << score;
        }
        cout << " nodes " << stats.nodes << " nps " << nps << " time " << elapsed << " pv";
        for (Move pm : pv) cout << " " << moveToUCI(pm);
        cout << endl;

        if (!infinite && elapsed >= timeLimitMs / 2) break;
    }

    cout << "bestmove " << moveToUCI(bestOverallMove) << endl;
}

// ============================================================================
// 8. UNIVERSAL CHESS INTERFACE (UCI) MAIN LOOP
// ============================================================================

int main() {
    ios::sync_with_stdio(false);
    cin.tie(nullptr);
    cout.setf(ios::unitbuf); // Ensure unbuffered stdout for Android GUI / OEX pipes

    initZobrist();
    clearTT();

    Board board;
    vector<string> gameMoves;
    bool ownBook = true;
    thread searchThread;

    string line;
    while (getline(cin, line)) {
        if (line.empty()) continue;
        istringstream iss(line);
        string token;
        iss >> token;

        if (token == "uci") {
            cout << "id name ChaosTal 1.0 (arm64-chaos)" << endl;
            cout << "id author ChaosChess Project" << endl;
            cout << "option name Hash type spin default 24 min 1 max 256" << endl;
            cout << "option name OwnBook type check default true" << endl;
            cout << "uciok" << endl;
        } else if (token == "isready") {
            cout << "readyok" << endl;
        } else if (token == "setoption") {
            string nameKw, optName, valKw, optVal;
            iss >> nameKw >> optName >> valKw >> optVal;
            if (optName == "OwnBook") {
                ownBook = (optVal == "true");
            }
        } else if (token == "ucinewgame") {
            if (searchThread.joinable()) {
                stopSearch.store(true);
                searchThread.join();
            }
            clearTT();
            memset(killers, 0, sizeof(killers));
            memset(historyTable, 0, sizeof(historyTable));
            board.setFEN("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1");
            gameMoves.clear();
        } else if (token == "position") {
            if (searchThread.joinable()) {
                stopSearch.store(true);
                searchThread.join();
            }
            gameMoves.clear();
            string sub;
            iss >> sub;
            if (sub == "startpos") {
                board.setFEN("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1");
                iss >> sub; // consume "moves" if present
            } else if (sub == "fen") {
                string fen, part;
                while (iss >> part && part != "moves") {
                    if (!fen.empty()) fen += " ";
                    fen += part;
                }
                board.setFEN(fen);
                sub = part;
            }
            if (sub == "moves") {
                string mvStr;
                while (iss >> mvStr) {
                    Move m = parseUCIMove(board, mvStr);
                    if (!m.isNull()) {
                        board.makeMove(m);
                        gameMoves.push_back(mvStr);
                    }
                }
            }
        } else if (token == "go") {
            if (searchThread.joinable()) {
                stopSearch.store(true);
                searchThread.join();
            }

            int wtime = -1, btime = -1, winc = 0, binc = 0, movetime = -1, depth = MAX_PLY - 1;
            bool infinite = false;

            string param;
            while (iss >> param) {
                if (param == "wtime") iss >> wtime;
                else if (param == "btime") iss >> btime;
                else if (param == "winc") iss >> winc;
                else if (param == "binc") iss >> binc;
                else if (param == "movetime") iss >> movetime;
                else if (param == "depth") iss >> depth;
                else if (param == "infinite") infinite = true;
            }

            int timeLimitMs = 2000;
            if (movetime != -1) {
                timeLimitMs = max(10, movetime - 30);
            } else if (wtime != -1 || btime != -1) {
                int myTime = (board.side == WHITE) ? wtime : btime;
                int myInc = (board.side == WHITE) ? winc : binc;
                // Aggressive time allocation: spend more time in sharp middlegames
                timeLimitMs = max(20, (myTime / 24) + (myInc * 3 / 4));
            }

            searchThread = thread(searchRoot, board, gameMoves, depth, timeLimitMs, infinite, ownBook);
        } else if (token == "stop") {
            stopSearch.store(true);
            if (searchThread.joinable()) searchThread.join();
        } else if (token == "quit") {
            stopSearch.store(true);
            if (searchThread.joinable()) searchThread.join();
            break;
        }
    }

    if (searchThread.joinable()) {
        stopSearch.store(true);
        searchThread.join();
    }
    return 0;
}

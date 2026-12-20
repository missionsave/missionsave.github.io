#ifndef FL_SCINTILLA_HPP
#define FL_SCINTILLA_HPP

#include <FL/Fl.H>
#include <FL/Fl_Menu_Bar.H>
#include <FL/Fl_Window.H>
#include <FL/fl_draw.H>

#include <atomic>
#include <ctime>
#include <functional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "Scintilla.h"
#include "scintilla_fltk_amalgamated.h"
#include "general.hpp"  // vint, vstring, lop, cotm, replace_All, split, ...

struct _FileEntry {
	std::string filename;
	std::time_t modified;
	std::time_t accesstime;
};

// Caret/scroll history used by back-navigation ("<" menu item)
struct uhist {
	std::vector<int> caretHistory;
	std::vector<int> viewHistory;  // first visible line
	int caretIndex = -1;
	bool suppressHistory = false;
};
extern std::unordered_map<sptr_t, uhist> vuhist;

struct fl_scintilla : public Fl_Scintilla {
	// ---- state ----
	sptr_t curr_file_pointer = 0;
	std::string filename, floaded, comment,project_name, folder = "repo/", version="current";
	bool allow = 0;
	std::function<void()> callbackOnload;

	// per-document view state (key = Scintilla document pointer)
	std::unordered_map<sptr_t, uptr_t> filesfirstline, filescaret;
	std::unordered_map<sptr_t, std::vector<int>> foldedHeadersMap;

	// debugger
	std::atomic<int> breakpoint{-1};
	std::atomic<bool> step{0};

	// file list / function list (JFB menu)
	std::vector<_FileEntry> vfiles;
	vint vline;
	vstring vlinestring, vtoggled;

	// not referenced in fl_scintilla.cpp, kept in case other files use them
	bool show_browser = 1;
	std::vector<std::string> tail_functions, hints;
	std::string sfunctions;

	// ---- construction / events ----
	fl_scintilla(int X, int Y, int W, int H, const char* l = 0);
	int handle(int e) override;

	// ---- text / file ----
	std::string getSelected();
	std::string getalltext();
	void save();
	void setnsaved();
	void toggle_comment();
	void set_lua();
	std::vector<_FileEntry> list_files_in_dir(const std::string path);

	// ---- search ----
	std::tuple<int, int> csearch(const char* needle, bool dirDown = true, int flags = SCFIND_MATCHCASE);
	void searchshow();

	// ---- fold / caret history / breakpoints ----
	void save_fold();
	void apply_fold();
	void FoldFirstLevel();
	void recordCaret();
	void gocaret(int dir);
	void setbreakpoint(int val = -1, bool setonly = 0);
	void navigatorSetUpdated();

	// ---- menu ----
	void update_menu();
	vstring getfuncs();

	class MyMenuBar : public Fl_Menu_Bar {
	   public:
		fl_scintilla* parent;
		MyMenuBar(int X, int Y, int W, int H, const char* L, fl_scintilla* p) : Fl_Menu_Bar(X, Y, W, H, L), parent(p) {}

	   protected:
		static constexpr int H_PAD = 14;  // horizontal padding FLTK adds around each header label
		static void item_cb(Fl_Widget* w, void* data);
		static void menu_callback_version(Fl_Widget* w, void* data);
		int handle(int ev) override;
	};
	MyMenuBar* fmb = nullptr;
};

#endif
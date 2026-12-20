// fl_scintilla.cpp - Scintilla editor widget for FLTK (Lua editing, folding, find box, breakpoints, file menu)

#include <FL/Enumerations.H>
#include <FL/Fl_Menu_Item.H>
#pragma region Includes_globals
#ifndef SC_CP_UTF8
#define SC_CP_UTF8 65001
#endif
#ifndef RGB
#define RGB(r, g, b) ((int)(((unsigned char)(r) | ((unsigned short)((unsigned char)(g)) << 8)) | (((unsigned int)(unsigned char)(b)) << 16)))
#endif

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "fl_scintilla.hpp"

#define SCINTILLA_FLTK_IMPLEMENTATION
#include "scintilla_fltk_amalgamated.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Window.H>
#include <FL/fl_ask.H>
#include <FL/filename.H>
#include <FL/x.H>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
#include "general.hpp"

#define IDM_DOT_MARKER 0
#define MARGIN_FOLD_INDEX 3

using namespace Scintilla;
using namespace std;

static void cb_editor(Scintilla::SCNotification* scn, void* data);
void setscint(fl_scintilla* editor, string path);
std::string load_app_font(const std::string& filename);  // defined elsewhere

struct sfiles {
	sptr_t p = 0;
	bool notsaved = 0;
};
unordered_map<string, sfiles> files;  // key = full path
bool loading = 0;

// Text of [a,b) from the editor
static std::string textRange(fl_scintilla* e, int a, int b) {
	std::string s(std::max(b - a, 0) + 1, '\0');
	Sci_TextRange tr;
	tr.chrg.cpMin = a;
	tr.chrg.cpMax = b;
	tr.lpstrText = s.data();
	e->SendEditor(SCI_GETTEXTRANGE, 0, (sptr_t)&tr);
	s.resize(strlen(s.c_str()));
	return s;
}

// Word under/before the caret
static std::string wordAtCaret(fl_scintilla* e) {
	int pos = e->SendEditor(SCI_GETCURRENTPOS, 0, 0);
	return textRange(e, e->SendEditor(SCI_WORDSTARTPOSITION, pos - 1, 0), e->SendEditor(SCI_WORDENDPOSITION, pos - 1, 0));
}

bool isFilenameValid(const char* filename) {
	if (!filename || strlen(filename) > 255) return false;
	try { return fs::exists(filename); } catch (...) { return false; }
}

bool sortByFilename(const _FileEntry& a, const _FileEntry& b) { return a.filename < b.filename; }
#pragma endregion Includes_globals

#pragma region find
class FixedSubWindow;
FixedSubWindow* wFind = 0;

// Small floating find box pinned to the top-right corner of the editor
class FixedSubWindow : public Fl_Window {
   public:
	class searchinput : public Fl_Input {
	   public:
		FixedSubWindow* owner = nullptr;
		searchinput(int x, int y, int w, int h) : Fl_Input(x, y, w, h) {
			box(FL_FLAT_BOX);
			color(FL_WHITE);
			textcolor(FL_BLACK);
			textfont(FL_HELVETICA_BOLD);
			textsize(14);
		}
		int handle(int ev) override {
			if (ev != FL_FOCUS) return Fl_Input::handle(ev);
			bool empty = !*value();
			if (empty) value("Find");
			position(0);
			mark(strlen(value()));
			if (!empty && owner) {  // focusing a filled box jumps to the next match
				owner->scint->SendEditor(SCI_HOME);
				owner->bdown->do_callback();
			}
			return 1;
		}
	};

	int fixed_w, fixed_h;
	searchinput* search;
	fl_scintilla* scint = nullptr;
	Fl_Box* tmi;  // "n/total" label
	Fl_Button *bdown, *bup;

	FixedSubWindow(int X, int Y, int W, int H, const char* L = 0) : Fl_Window(X, Y, W, H, L), fixed_w(W), fixed_h(H) {
		auto* bclose = new Fl_Button(w() - 21, 1, 20, 20, "x");
		bclose->callback([](Fl_Widget*, void* v) {
			auto* s = (FixedSubWindow*)v;
			s->scint->take_focus();
			s->hide();
		}, this);

		search = new searchinput(1, 1, w() * 0.45, 20);
		search->owner = this;

		int xs = search->w() + 1;
		bup = new Fl_Button(xs, 1, 20, 20, "@-38->");
		bdown = new Fl_Button(xs + 20, 1, 20, 20, "@-32->");
		bup->labelcolor(FL_RED);
		bdown->labelcolor(FL_RED);
		bdown->callback([](Fl_Widget*, void* v) { ((FixedSubWindow*)v)->find(true); }, this);
		bup->callback([](Fl_Widget*, void* v) { ((FixedSubWindow*)v)->find(false); }, this);
		tmi = new Fl_Box(xs + 40, 1, 20, 20);
		end();
	}

	void find(bool down) {
		auto [total, idx] = scint->csearch(search->value(), down);
		tmi->copy_label((to_string(idx + 1) + "/" + to_string(total)).c_str());
	}

	int handle(int ev) override {
		if (ev == FL_KEYDOWN && Fl::event_key() == FL_Escape) hide();
		return Fl_Window::handle(ev);
	}

	// Ignore requested size; stay pinned to the editor's top-right corner
	void resize(int X, int Y, int W, int H) override {
		Fl_Window::resize(scint ? scint->x() + scint->w() - fixed_w - 16 : X, Y, fixed_w, fixed_h);
	}
};

void fl_scintilla::searchshow() {
	if (!wFind) {
		Fl_Group::current(parent());  // important: the find box must be a sibling of the editor
		const int sz = 190;
		wFind = new FixedSubWindow(x() + w() - sz - 16, y(), sz, 22, "@25-> ⚲");
		wFind->color(FL_RED);
	}
	string sel = getSelected();
	wFind->scint = this;
	wFind->show();
	wFind->search->value(sel.c_str());
	wFind->search->take_focus();
}

// Finds all matches, selects the next/previous one relative to the selection.
// Returns {total matches, 0-based index of the current hit}.
std::tuple<int, int> fl_scintilla::csearch(const char* needle, bool dirDown, int flags) {
	if (!needle || !*needle) return {0, -1};
	const int docLen = SendEditor(SCI_GETTEXTLENGTH);
	const int matchLen = (int)strlen(needle);
	if (docLen <= 0) return {0, -1};

	vector<int> hits;  // non-overlapping match starts
	SendEditor(SCI_SETSEARCHFLAGS, flags, 0);
	for (int from = 0;;) {
		SendEditor(SCI_SETTARGETSTART, from, 0);
		SendEditor(SCI_SETTARGETEND, docLen, 0);
		int pos = SendEditor(SCI_SEARCHINTARGET, matchLen, (sptr_t)needle);
		if (pos == -1) break;
		hits.push_back(pos);
		from = pos + matchLen;
	}
	if (hits.empty()) return {0, -1};

	const int selStart = SendEditor(SCI_GETSELECTIONSTART, 0, 0);
	const int selEnd = SendEditor(SCI_GETSELECTIONEND, 0, 0);
	const int n = (int)hits.size();

	int idx = -1;  // VSCode-style next/previous with wrap-around
	if (dirDown) {
		for (int i = 0; i < n && idx < 0; ++i)
			if (hits[i] >= selEnd) idx = i;
		if (idx < 0) idx = 0;
	} else {
		for (int i = n - 1; i >= 0 && idx < 0; --i)
			if (hits[i] < selStart) idx = i;
		if (idx < 0) idx = n - 1;
	}

	const int found = hits[idx];
	SendEditor(SCI_ENSUREVISIBLE, SendEditor(SCI_LINEFROMPOSITION, found));  // unfold if hidden
	SendEditor(SCI_GOTOPOS, found);
	SendEditor(SCI_SETSEL, found, found + matchLen);
	take_focus();
	return {n, idx};
}
#pragma endregion find

#pragma region menu

static void saveCb(Fl_Widget*, void* ud) {
    auto* editor = static_cast<fl_scintilla*>(ud);
	std::system("pkill -x joints_test >/dev/null 2>&1");
	if(std::filesystem::path(editor->filename).extension().string() ==".c"){
		editor->save(); editor->update_menu();

		thread([editor]{ 
			string s=editor->filename;
			s.replace(s.rfind('/') + 1, std::string::npos, "joints.c");
			string cmd =
			"gcc -std=c2x -O2 -DTEST_MAIN -DSEND_OCCT "+s+" -lm -pthread -o joints_test "
			"&& ./joints_test -static";

			int rc = std::system(cmd.c_str());
			if (rc != 0) {
				std::cerr << "Command failed with status: " << rc << "\n";
				return ;
			}
		}).detach();
		return;
	}
	editor->save(); editor->update_menu();
	if (editor->callbackOnload) editor->callbackOnload();
}
static void menu_callback(Fl_Widget* w, void* data) {
	auto* menu = (Fl_Menu_Bar*)w;
	auto* vs = (fl_scintilla*)data;
	const Fl_Menu_Item* m = menu->mvalue();
	vs->navigatorSetUpdated();
	if (!m || !m->label()) return;

	vs->SendEditor(SCI_MARKERDELETEALL, IDM_DOT_MARKER);
	string path = vs->folder + m->label() + "/"+vs->version+"/master.lua";
	// string path = vs->folder + m->label() + "/"+version+"/master.lua";
	vs->project_name=vs->folder + m->label();
	if (!path.empty() && path.back() == '*') path.pop_back();  // "modified" marker
	setscint(vs, path);
	if (vs->callbackOnload) vs->callbackOnload();  // run after file is opened
	vs->update_menu();
}
static void menu_callback_c(Fl_Widget* w, void* data) {
	auto* menu = (Fl_Menu_Bar*)w;
	auto* vs = (fl_scintilla*)data;
	const Fl_Menu_Item* m = menu->mvalue();
	vs->navigatorSetUpdated();
	if (!m || !m->label()) return;

	vs->SendEditor(SCI_MARKERDELETEALL, IDM_DOT_MARKER);
	string path = vs->project_name+"/"+vs->version+"/" + m->label();
	// string path = vs->folder + m->label() + "/current/master.lua";
	// vs->project_name=vs->folder + m->label();
	if (!path.empty() && path.back() == '*') path.pop_back();  // "modified" marker
	setscint(vs, path);
	// if (vs->callbackOnload) vs->callbackOnload();  // run after file is opened
	vs->update_menu();
}
std::string currentTimestamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);

    std::tm tm_buf{};
#if defined(_WIN32)
    localtime_s(&tm_buf, &tt);
#else
    localtime_r(&tt, &tm_buf);
#endif

    std::ostringstream oss;
    oss << std::put_time(&tm_buf, "%Y-%m-%d_%H-%M-%S");
    return oss.str();
}
static void saveVersionCb(Fl_Widget*, void* ud) {
    auto* vs = static_cast<fl_scintilla*>(ud);
    if (!vs) return;
    const fs::path base_dir = fs::path(vs->project_name);
    const fs::path src_dir  = base_dir / "current";
    const fs::path dst_dir  = base_dir / currentTimestamp();
    std::error_code ec;
    if (!fs::exists(src_dir, ec) || !fs::is_directory(src_dir, ec)) {
        fl_alert("Source directory does not exist:\n%s", src_dir.string().c_str());
        return;
    }
    fs::create_directories(dst_dir, ec);
    if (ec) {
        fl_alert("Failed to create version directory:\n%s", ec.message().c_str());
        return;
    }
    const auto opts = fs::copy_options::recursive | fs::copy_options::overwrite_existing;
    fs::copy(src_dir, dst_dir, opts, ec);
    if (ec) {
        fl_alert("Failed to copy files:\n%s", ec.message().c_str());
        return;
    }
}
// "Files/New": modal dialog asking for a file name; re-asks on empty/duplicate name
static void newFileCb(Fl_Widget*, void* ud) {
	auto* self = (fl_scintilla*)ud;
	if (self->folder.empty()) self->folder = ".";

	struct State { Fl_Window* w; bool saved; };
	string name, fullpath;

	for (;;) {
		auto* win = new Fl_Window(440, 160, "Save New File");
		auto* dir = new Fl_Box(20, 15, 220, 25, self->folder.c_str());
		dir->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
		dir->labelsize(13);
		auto* lbl = new Fl_Box(20, 55, 80, 30, "Filename:");
		lbl->align(FL_ALIGN_RIGHT | FL_ALIGN_INSIDE);
		lbl->labelsize(14);
		auto* input = new Fl_Input(105, 55, 130, 30);
		input->textsize(16);
		input->value("new");
		auto* ext = new Fl_Box(input->x() + input->w(), input->y(), 50, 30, ".lua");
		ext->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
		ext->labelsize(14);
		auto* cancel = new Fl_Button(240, 110, 90, 35, "Cancel");
		auto* ok = new Fl_Button(340, 110, 90, 35, "Save");
		win->end();
		win->set_modal();

		State st{win, false};
		auto save_cb = [](Fl_Widget*, void* p) { ((State*)p)->saved = true; ((State*)p)->w->hide(); };
		auto cancel_cb = [](Fl_Widget*, void* p) { ((State*)p)->w->hide(); };
		ok->callback(save_cb, &st);
		cancel->callback(cancel_cb, &st);
		input->when(FL_WHEN_ENTER_KEY);
		input->callback(save_cb, &st);

		win->show();
		while (win->shown()) Fl::wait();
		string base = input->value();
		delete win;

		if (!st.saved) return;  // cancelled (button or window close)
		if (base.empty()) { fl_alert("Filename cannot be empty.\n\nPlease provide a name."); continue; }

		name = base + ".lua";
		fullpath = self->folder;
		if (fullpath.back() != '/' && fullpath.back() != '\\') fullpath += "/";
		fullpath += name;
		if (fs::exists(fullpath)) { fl_alert("A file with this name already exists.\n\nPlease choose a different name."); continue; }
		break;
	}

	std::ofstream(fullpath, std::ios::binary);  // create empty file
	self->update_menu();
	setscint(self, self->folder + name);
}

static void foldAllCb(Fl_Widget*, void* ud) { ((fl_scintilla*)ud)->FoldFirstLevel(); }
static void backCb(Fl_Widget*, void* ud) { ((fl_scintilla*)ud)->gocaret(-1); }

static void stepCb(Fl_Widget*, void* ud) {
	auto* self = (fl_scintilla*)ud;
	if (self->breakpoint > -1)
		self->step = 1;
	else
		fl_message(
			"Click on the left side of the line number in the vertical bar to set a breakpoint,\n"
			"then press Ctrl+S to start step-by-step debugging.");
}

static void exitDebugCb(Fl_Widget*, void* ud) {
	auto* self = (fl_scintilla*)ud;
	self->breakpoint = -1;
	self->step = 0;
	self->SendEditor(SCI_MARKERDELETEALL, IDM_DOT_MARKER);
}

// Rebuilds the whole menu bar (file list is sorted by last access)
void fl_scintilla::update_menu() {
	window()->begin();
	if (fmb) {
		fmb->clear();
		fmb->hide();
		fmb->redraw();
		delete fmb;
	}
	fmb = new MyMenuBar(x(), y(), w(), 22, 0, this);
	if (y() == 0) {  // make room for the bar above the editor
		size(w(), h() - 22);
		position(x(), y() + 22);
	}
	fmb->position(fmb->x(), 0);

	fmb->add("Files", 0, 0, 0, FL_SUBMENU);
	fmb->add("Files/New", 0, newFileCb, this, 0);
	fmb->add("Files/Save", FL_CTRL+'s', saveCb, this, 0);
	fmb->add("Files/Save Current Version", 0, saveVersionCb, this, FL_MENU_DIVIDER);
	fmb->add("JFB", 0, 0, 0, FL_SUBMENU);  // filled on click, see MyMenuBar::handle

	vfiles = list_files_in_dir(folder);
	std::sort(vfiles.begin(), vfiles.end(), [](const _FileEntry& a, const _FileEntry& b) { return a.accesstime > b.accesstime; });

	string fn = folder;
	replace_All(fn, "/", "");
	fmb->add(("Files/Folder " + fn).c_str(), 0, 0, 0, FL_MENU_DIVIDER | FL_MENU_INACTIVE);
	for (const auto& f : vfiles){
		if(filename=="")filename=fs::path(f.filename).filename().string() + "/"+version+"/master.lua";
		 fmb->add(("Files/" + fs::path(f.filename).filename().string()).c_str(), 0, menu_callback, this);
	}

	fmb->add("View/Fold all", 0, foldAllCb, this);
	fmb->add("Debug/Step", FL_F + 11, stepCb, this);
	fmb->add("Debug/Exit debug", FL_F + 12, exitDebugCb, this);
	fmb->add("<", 0, backCb, this);
}
auto repl(fs::path p, std::string_view v) {
    auto f = p.filename(); p = p.parent_path().parent_path();
    return p / v / f;
}
void fl_scintilla::MyMenuBar::menu_callback_version(Fl_Widget* w, void* data) {
	auto* menu = (Fl_Menu_Bar*)w;
	auto* editor = (fl_scintilla*)data;
	auto* item = (Fl_Menu_Item*)menu->mvalue();
	if (!item) return;

	string current_filename=editor->filename;

	editor->version=item->label();
	
	const Fl_Menu_Item* m = menu->mvalue();
	editor->navigatorSetUpdated();
	if (!m || !m->label()) return;

	editor->SendEditor(SCI_MARKERDELETEALL, IDM_DOT_MARKER);
	string path = editor->project_name + "/"+editor->version+"/master.lua"; 
	if (!path.empty() && path.back() == '*') path.pop_back();  // "modified" marker

	setscint(editor, path);
	if (editor->callbackOnload) editor->callbackOnload();  // run after file is opened
	editor->update_menu(); 
	std::thread([current_filename,editor] { 
		lop(i,0,10){
			sleepms(200);
			if(!loading){ 
				if(std::filesystem::path(current_filename).extension().string() ==".c"){
					string path=repl(current_filename,editor->version);
					if(filesystem::exists(path))setscint(editor, path);
					break;;
				}
			}
		} }).detach();
}

// "JFB" menu: lists the Lua functions of the current file, click to scroll there
void fl_scintilla::MyMenuBar::item_cb(Fl_Widget* w, void* data) {
	auto* menu = (Fl_Menu_Bar*)w;
	auto* editor = (fl_scintilla*)data;
	auto* item = (Fl_Menu_Item*)menu->mvalue();
	if (!item) return;

	if (Fl::event_x() <= 25) {  // click on the checkbox square: keep menu behaviour
		menu->play_menu(item);
		return;
	}

	int sel = -1;
	for (size_t i = 0; i < editor->vlinestring.size(); ++i)
		if (editor->vlinestring[i] == item->label()) { sel = (int)i; break; }
	if (sel < 0 || sel >= (int)editor->vline.size()) return;

	int line = editor->vline[sel];
	int visual = editor->SendEditor(SCI_VISIBLEFROMDOCLINE, line);  // wrap-aware
	int top = editor->SendEditor(SCI_GETFIRSTVISIBLELINE);
	editor->SendEditor(SCI_LINESCROLL, 0, visual - top);
	int pos = editor->SendEditor(SCI_POSITIONFROMLINE, line);
	editor->SendEditor(SCI_SETSEL, pos, pos);
}
void add_divider_before(Fl_Menu_ *menu, const char *path) {
	int idx = menu->find_index(path);
	if (idx <= 0) return; // no preceding item in this menu/submenu
  
	Fl_Menu_Item *items = const_cast<Fl_Menu_Item *>(menu->menu());
	Fl_Menu_Item *prev  = &items[idx - 1];
  
	// Avoid turning a submenu end-sentinel (label() == nullptr) into a divider
	if (prev->label() && !(prev->flags & FL_SUBMENU)) {
	  prev->flags |= FL_MENU_DIVIDER;
	}
  }
  
int fl_scintilla::MyMenuBar::handle(int ev) {
	if (ev != FL_PUSH) return Fl_Menu_Bar::handle(ev);

	const int idx = find_index("JFB");
	// auto *menu = static_cast<Fl_Menu_ *>(w);
	const Fl_Menu_Item* items = menu();
	if (idx < 0 || !items) return Fl_Menu_Bar::handle(ev);
	// x origin of the "JFB" header = sum of the widths of the headers before it
	fl_font(FL_HELVETICA, 14);
	int originX = x();
	for (int i = 0; i < idx && items[i].text; ++i)
		if (items[i].flags & FL_SUBMENU) originX += (int)fl_width(items[i].text) + H_PAD;
	const int hdrW = (int)fl_width(items[idx].text) + H_PAD;

	const int ex = Fl::event_x();
	if (ex < originX || ex >= originX + hdrW) return Fl_Menu_Bar::handle(ev);
 
	// Click landed on "JFB": rebuild its items from the current document
	clear_submenu(idx);
	vstring val = parent->getfuncs();

	
	string last;
	{
		int idx = add("JFB/Joints", 0, 0, 0, FL_MENU_INACTIVE);
		if (idx >= 0) {
		Fl_Menu_Item *item = const_cast<Fl_Menu_Item *>(&menu()[idx]);
		item->labelfont(FL_HELVETICA_BOLD);
		item->labelcolor(FL_BLUE); // com FL_MENU_INACTIVE, o FLTK vai esbater a cor
		}
	}	
	add_divider_before(this,"JFB/Joints");
cotm(parent->version);
	if(fs::exists(parent->project_name+"/"+parent->version+"/"))
	for (auto& e : fs::directory_iterator(parent->project_name+"/"+parent->version+"/"))
        if (e.is_regular_file() && e.path().extension() == ".c"){
            last= "JFB/" + e.path().filename().string();
				add(last.c_str(), 0, menu_callback_c, (void*)parent, 0);
		}

 
	{
		int idx = add("JFB/Functions", 0, 0, 0, FL_MENU_INACTIVE);
		if (idx >= 0) {
		Fl_Menu_Item *item = const_cast<Fl_Menu_Item *>(&menu()[idx]);
		item->labelfont(FL_HELVETICA_BOLD);
		item->labelcolor(FL_BLUE); // com FL_MENU_INACTIVE, o FLTK vai esbater a cor
		}
	}	
	add_divider_before(this,"JFB/Functions");
	
	// if (val.size() < 2) return 0;
	for (size_t i = 0; i + 1 < val.size(); ++i) {  // last entry is the empty tail after the final '\n'
		last = "JFB/" + val[i];
		add(last.c_str(), 0, item_cb, (void*)parent, 0);
		// add(last.c_str(), 0, item_cb, (void*)parent, FL_MENU_TOGGLE);
	}

	
	{
		int idx = add("JFB/Versions", 0, 0, 0, FL_MENU_INACTIVE);
		if (idx >= 0) {
		Fl_Menu_Item *item = const_cast<Fl_Menu_Item *>(&menu()[idx]);
		item->labelfont(FL_HELVETICA_BOLD);
		item->labelcolor(FL_BLUE); // com FL_MENU_INACTIVE, o FLTK vai esbater a cor
		}
	}	
	add_divider_before(this,"JFB/Versions");

	fs::path root(parent->project_name);
	std::error_code ec;
	if (fs::exists(root, ec) && fs::is_directory(root, ec)) {
		std::vector<std::string> dirs;		
		for (const auto& entry : fs::directory_iterator(root, fs::directory_options::skip_permission_denied, ec)) {
			std::error_code status_ec;
			if (entry.is_directory(status_ec)) {
				dirs.push_back(entry.path().filename().string());
			}
		}		
		std::sort(dirs.begin(), dirs.end(), std::greater<std::string>());
	
		for (const auto& name : dirs) {
			last = "JFB/" + name;
			add(last.c_str(), 0, menu_callback_version, (void*)parent, 0);
		}
	}
		


	menu_end();
	redraw();
	if (const Fl_Menu_Item* child = find_item(last.c_str())) play_menu(child);
	return 1;
}
#pragma endregion menu

#pragma region constructor_and_events
fl_scintilla::fl_scintilla(int X, int Y, int W, int H, const char* l) : Fl_Scintilla(X, Y, W, H, l) {
	SendEditor(SCI_SETCODEPAGE, SC_CP_UTF8, 0);
	set_lua();
	SetNotify(cb_editor, this);
	SendEditor(SCI_AUTOCSETAUTOHIDE, 0);
	update_menu();
}

int fl_scintilla::handle(int e) {
	if (e == FL_KEYDOWN) {
		const int key = Fl::event_key();
		if (Fl::event_state(FL_CTRL)) {
			switch (key) {
				case 'b': return 0;
				// case 's': save(); update_menu(); return 0;
				case 's':  return Fl_Scintilla::handle(e);
				case 'f': searchshow(); return 1;
				case 'q': toggle_comment(); return 1;
			}
		}
		if (key == FL_Escape) {
			if (wFind) wFind->hide();
			SendEditor(SCI_AUTOCCANCEL);
			return 1;
		}
		if (key == FL_BackSpace || key == FL_Delete || key == FL_Tab) {
			Fl_Scintilla::handle(e);
			navigatorSetUpdated();
			return 1;
		}
	}

	if (e == FL_PASTE) {  // pasted/dropped text that is an existing file path opens that file
		const char* text = Fl::event_text();
		if (!isFilenameValid(text)) {
			Fl_Scintilla::handle(FL_PASTE);
			navigatorSetUpdated();
		} else {
			fprintf(stderr, "Dropped: %s\n", text);
			setscint(this, text);
		}
		return 1;
	}
	return Fl_Scintilla::handle(e);
}

// Images used by the autocomplete list (9x9 XPM)
static const char* minus_xpm[] = {
	"     9     9       16            1",
	"` c #8c96ac", ". c #c4d0da", "# c #daecf4", "a c #ccdeec", "b c #eceef4", "c c #e0e5eb", "d c #a7b7c7", "e c #e4ecf0",
	"f c #d0d8e2", "g c #b7c5d4", "h c #fafdfc", "i c #b4becc", "j c #d1e6f1", "k c #e4f2fb", "l c #ecf6fc", "m c #d4dfe7",
	"hbc.i.cbh", "bffeheffb", "mfllkllfm", "gjkkkkkji", "da`````jd", "ga#j##jai", "f.k##k#.a", "#..jkj..#", "hemgdgc#h"};
static const char* plus_xpm[] = {
	"     9     9       16            1",
	"` c #242e44", ". c #8ea0b5", "# c #b7d5e4", "a c #dcf2fc", "b c #a2b8c8", "c c #ccd2dc", "d c #b8c6d4", "e c #f4f4f4",
	"f c #accadc", "g c #798fa4", "h c #a4b0c0", "i c #cde5f0", "j c #bcdeec", "k c #ecf1f6", "l c #acbccc", "m c #fcfefc",
	"mech.hcem", "eldikille", "dlaa`akld", ".#ii`ii#.", "g#`````fg", ".fjj`jjf.", "lbji`ijbd", "khb#idlhk", "mkd.ghdkm"};
// Called by Scintilla for every notification
static void cb_editor(Scintilla::SCNotification* scn, void* data) {
	if (loading) return;
	auto* ed = (fl_scintilla*)data;
	const int code = scn->nmhdr.code;

	if (code == SCN_UPDATEUI) ed->recordCaret();

	if (code == SCN_MARGINCLICK) {
		int line = ed->SendEditor(SCI_LINEFROMPOSITION, scn->position);
		if (scn->margin == MARGIN_FOLD_INDEX) ed->SendEditor(SCI_TOGGLEFOLD, line);
		if (scn->margin == 1) ed->setbreakpoint(line);
	}
	if (code != SCN_CHARADDED) return;

	if (ed->curr_file_pointer > 0) ed->navigatorSetUpdated();

	// auto-indent: copy the previous line's leading whitespace
	if (scn->ch == '\n') {
		int cur = ed->SendEditor(SCI_GETCURRENTPOS, 0, 0);
		int line = ed->SendEditor(SCI_LINEFROMPOSITION, cur, 0);
		if (line > 0) {
			char buf[256] = {0};
			int len = ed->SendEditor(SCI_LINELENGTH, line - 1, 0);
			if (len > 0 && len < 256) {
				ed->SendEditor(SCI_GETLINE, line - 1, (sptr_t)buf);
				string indent;
				for (int i = 0; i < len && (buf[i] == ' ' || buf[i] == '\t'); ++i) indent += buf[i];
				ed->SendEditor(SCI_REPLACESEL, 0, (sptr_t)indent.c_str());
			}
		}
	}

	// ---- call tips ("name-" shows the signature, ',' advances, '=' closes) and autocomplete ----
	static const char* funcList[] = {"file-", "MoveWindow("};
	static const char* funcDesc[] = {
		"HWND CreateWindow-LPCTSTR lpClassName, LPCTSTR lpWindowName, DWORD dwStyle,  PVOID lpParam=",
		"BOOL MoveWindow-HWND hWnd, int X, int Y, int nWidth, int nHeight, BOOL bRepaint="};
	static const char* curDesc = nullptr;    // description currently shown
	static const char* nextParam = nullptr;  // start of the next parameter to highlight

	auto paramEnd = [](const char* s) { const char* e = strchr(s, ','); return e ? e : strchr(s, '='); };
	auto highlight = [&](const char* s, const char* e) {
		ed->SendEditor(SCI_CALLTIPSETHLT, s - curDesc, e - curDesc);
		nextParam = e + 1;
	};

	if (scn->ch == '-') {
		string word = wordAtCaret(ed);
		for (size_t i = 0; i < sizeof(funcList) / sizeof(*funcList); ++i) {
			if (word.rfind(funcList[i], 0) != 0) continue;
			curDesc = funcDesc[i];
			ed->SendEditor(SCI_CALLTIPSHOW, ed->SendEditor(SCI_GETCURRENTPOS), (sptr_t)curDesc);
			const char* s = strchr(curDesc, '-') + 1;
			highlight(s, paramEnd(s));
			break;
		}
	} else if (scn->ch == '=') {
		ed->SendEditor(SCI_CALLTIPCANCEL);
		curDesc = nextParam = nullptr;
	} else if (scn->ch == ',' && curDesc && ed->SendEditor(SCI_CALLTIPACTIVE)) {
		const char* e = paramEnd(nextParam);
		if (e) highlight(nextParam, e); else ed->SendEditor(SCI_CALLTIPCANCEL);
	} else if (scn->ch == '.' && wordAtCaret(ed) == "file.") {
		ed->SendEditor(SCI_REGISTERIMAGE, 2, (sptr_t)minus_xpm);
		ed->SendEditor(SCI_REGISTERIMAGE, 5, (sptr_t)plus_xpm);
		ed->SendEditor(SCI_AUTOCSHOW, 0, (sptr_t)"close?2 eof?4 goodjhfg open?5 rdbuf1中文 size t1 t2 t3 t4 t5?5");
	}
}

#pragma endregion constructor_and_events

#pragma region editing
// Ctrl+Q: comment/uncomment the selected lines
void fl_scintilla::toggle_comment() {
	const int docLen = SendEditor(SCI_GETLENGTH);
	if (docLen <= 0) return;
	const int start = SendEditor(SCI_GETSELECTIONSTART), end = SendEditor(SCI_GETSELECTIONEND);
	if (start < 0 || end < 0 || start > docLen || end > docLen) return;

	const int first = SendEditor(SCI_LINEFROMPOSITION, start), last = SendEditor(SCI_LINEFROMPOSITION, end);
	if (first < 0 || last < 0) return;
	const int clen = (int)comment.size();

	auto indentPos = [&](int line) { return (int)SendEditor(SCI_GETLINEINDENTPOSITION, line); };
	auto isEmpty = [&](int line) { return SendEditor(SCI_GETLINEENDPOSITION, line) <= SendEditor(SCI_POSITIONFROMLINE, line); };
	auto isCommented = [&](int line) { int p = indentPos(line); return textRange(this, p, p + clen) == comment; };

	bool allCommented = true;
	for (int line = first; line <= last && allCommented; ++line)
		if (!isEmpty(line) && !isCommented(line)) allCommented = false;

	SendEditor(SCI_BEGINUNDOACTION);
	for (int line = first; line <= last; ++line) {
		if (isEmpty(line)) continue;
		int p = indentPos(line);
		if (!allCommented) {
			SendEditor(SCI_INSERTTEXT, p, (sptr_t)comment.c_str());
		} else if (isCommented(line)) {
			SendEditor(SCI_SETTARGETSTART, p);
			SendEditor(SCI_SETTARGETEND, p + clen);
			SendEditor(SCI_REPLACETARGET, 0, (sptr_t) "");
		}
	}
	patchfix();
	SendEditor(SCI_ENDUNDOACTION);
}

string fl_scintilla::getSelected() {
	int len = SendEditor(SCI_GETSELECTIONEND, 0, 0) - SendEditor(SCI_GETSELECTIONSTART, 0, 0);
	std::string s(len + 1, '\0');
	SendEditor(SCI_GETSELTEXT, 0, (sptr_t)s.data());
	s.resize(len);
	return s;
}

std::string fl_scintilla::getalltext() {
	const auto len = static_cast<size_t>(SendEditor(SCI_GETTEXTLENGTH, 0, 0));
	std::string s(len, '\0');
	SendEditor(SCI_GETTEXT, len + 1, reinterpret_cast<sptr_t>(s.data()));
	return s;
}

void fl_scintilla::save() {
	if (!SendEditor(SCI_GETMODIFY, 0, 0) || !fs::exists(filename)) return;
	FILE* fp = fopen(filename.c_str(), "wb");
	if (!fp) return;
	const char* text = (const char*)SendEditor(SCI_GETCHARACTERPOINTER, 0, 0);
	fwrite(text, 1, SendEditor(SCI_GETLENGTH, 0, 0), fp);
	fclose(fp);
	SendEditor(SCI_SETSAVEPOINT, 0, 0);
	files[filename].notsaved = SendEditor(SCI_GETMODIFY, 0, 0);
	setnsaved();
}

void fl_scintilla::setnsaved() {}  // no-op: the file-list browser that showed "*" no longer exists

// Records view/caret/modified state of the current document
void fl_scintilla::navigatorSetUpdated() {
	recordCaret();
	save_fold();
	filesfirstline[curr_file_pointer] = SendEditor(SCI_DOCLINEFROMVISIBLE, SendEditor(SCI_GETFIRSTVISIBLELINE, 0, 0), 0);
	filescaret[curr_file_pointer] = SendEditor(SCI_GETCURRENTPOS);
	files[filename].notsaved = SendEditor(SCI_GETMODIFY, 0, 0);
	setnsaved();
}

// Lowercased names of all "function ..." lines; also fills vline (line numbers) and vlinestring
vstring fl_scintilla::getfuncs() {
	const int lineCount = SendEditor(SCI_GETLINECOUNT);
	vint lines;
	string all;
	for (int line = 0; line < lineCount; ++line) {
		int len = SendEditor(SCI_LINELENGTH, line);
		if (len <= 0) continue;
		int a = SendEditor(SCI_POSITIONFROMLINE, line);
		string s = textRange(this, a, a + len);

		size_t b = s.find_first_not_of(" \t");
		if (b == string::npos) continue;
		s = s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
		for (char& c : s) c = std::tolower((unsigned char)c);

		if (s.rfind("function", 0) != 0 || s.size() <= 9) continue;
		all += s.substr(9) + "\n";
		lines.push_back(line);
	}
	vline = lines;
	vlinestring = split(all, "\n");
	return vlinestring;
}
#pragma endregion editing

#pragma region fold_and_navigation
void fl_scintilla::apply_fold() {
	for (int line : foldedHeadersMap[curr_file_pointer]) SendEditor(SCI_TOGGLEFOLD, line, 0);
}

void fl_scintilla::save_fold() {
	auto& folded = foldedHeadersMap[curr_file_pointer];
	folded.clear();
	const int lineCount = SendEditor(SCI_GETLINECOUNT, 0, 0);
	for (int line = 0; line < lineCount; ++line)
		if ((SendEditor(SCI_GETFOLDLEVEL, line, 0) & SC_FOLDLEVELHEADERFLAG) && !SendEditor(SCI_GETFOLDEXPANDED, line, 0))
			folded.push_back(line);
}

// Collapses every top-level fold header
void fl_scintilla::FoldFirstLevel() {
	const int lineCount = SendEditor(SCI_GETLINECOUNT, 0, 0);
	for (int i = 0; i < lineCount; ++i) {
		int level = SendEditor(SCI_GETFOLDLEVEL, i, 0);
		if ((level & SC_FOLDLEVELHEADERFLAG) && (level & SC_FOLDLEVELNUMBERMASK) == SC_FOLDLEVELBASE && SendEditor(SCI_GETFOLDEXPANDED, i, 0))
			SendEditor(SCI_TOGGLEFOLD, i, 0);
	}
}

std::unordered_map<sptr_t, uhist> vuhist;

// Back/forward through caret history, skipping jumps of <= 2 lines
void fl_scintilla::gocaret(int dir) {
	uhist& h = vuhist[curr_file_pointer];
	if (h.caretHistory.empty()) return;

	const int curLine = SendEditor(SCI_LINEFROMPOSITION, SendEditor(SCI_GETCURRENTPOS));
	int idx = h.caretIndex;
	for (;;) {
		idx += dir;
		if (idx < 0 || idx >= (int)h.caretHistory.size()) return;
		if (abs((int)SendEditor(SCI_LINEFROMPOSITION, h.caretHistory[idx]) - curLine) > 2) break;
	}
	h.caretIndex = idx;

	h.suppressHistory = true;
	SendEditor(SCI_GOTOPOS, h.caretHistory[idx]);
	SendEditor(SCI_SETFIRSTVISIBLELINE, h.viewHistory[idx]);
	h.suppressHistory = false;
}

void fl_scintilla::recordCaret() {
	uhist& h = vuhist[curr_file_pointer];
	if (h.suppressHistory) return;

	const int pos = SendEditor(SCI_GETCURRENTPOS);
	if (!h.caretHistory.empty() && h.caretHistory.back() == pos) return;

	if (h.caretIndex + 1 < (int)h.caretHistory.size()) {  // drop the "forward" part
		h.caretHistory.resize(h.caretIndex + 1);
		h.viewHistory.resize(h.caretIndex + 1);
	}
	h.caretHistory.push_back(pos);
	h.viewHistory.push_back(SendEditor(SCI_GETFIRSTVISIBLELINE));
	h.caretIndex = (int)h.caretHistory.size() - 1;
}
#pragma endregion fold_and_navigation

#pragma region breakpoint
// Next line after startLine that is not blank and not a comment (handles /* */ blocks)
static int nextUsefulLine(int startLine, fl_scintilla* ed) {
	const int total = ed->SendEditor(SCI_GETLINECOUNT);
	bool inBlock = false;
	auto skipWs = [](char* p) { while (*p && isspace((unsigned char)*p)) ++p; return p; };

	for (int line = startLine + 1; line < total; ++line) {
		int len = ed->SendEditor(SCI_LINELENGTH, line);
		if (len <= 1) continue;

		string buf(len + 1, '\0');
		ed->SendEditor(SCI_GETLINE, line, (sptr_t)buf.data());
		char* p = skipWs(buf.data());
		if (!*p) continue;

		if (inBlock) {  // inside /* ... */: look for the end
			char* e = strstr(p, "*/");
			if (!e) continue;
			p = skipWs(e + 2);
			if (!*p) continue;
			inBlock = false;
		}
		if (strncmp(p, "/*", 2) == 0) {
			char* e = strstr(p + 2, "*/");
			if (!e) { inBlock = true; continue; }
			p = skipWs(e + 2);
			if (!*p) continue;
		}
		if (!ed->comment.empty() && strncmp(p, ed->comment.c_str(), ed->comment.size()) == 0) continue;
		return line;
	}
	return -1;
}

// setonly=0: toggle/advance the breakpoint at `val` (-1 = step to next line)
// setonly=1: just mark line `val` and center it on screen
void fl_scintilla::setbreakpoint(int val, bool setonly) {
	static bool markerDefined = 0;
	if (!markerDefined) {
		SendEditor(SCI_MARKERDEFINE, IDM_DOT_MARKER, SC_MARK_CIRCLE);
		SendEditor(SCI_MARKERSETFORE, IDM_DOT_MARKER, RGB(255, 0, 0));
		SendEditor(SCI_MARKERSETBACK, IDM_DOT_MARKER, RGB(255, 0, 0));
		markerDefined = 1;
	}
	SendEditor(SCI_MARKERDELETEALL, IDM_DOT_MARKER);

	if (setonly) {
		SendEditor(SCI_MARKERADD, val, IDM_DOT_MARKER);
		SendEditor(SCI_ENSUREVISIBLE, val);  // unfold if needed
		int display = SendEditor(SCI_VISIBLEFROMDOCLINE, val);
		int first = display - (int)SendEditor(SCI_LINESONSCREEN) / 2;
		SendEditor(SCI_SETFIRSTVISIBLELINE, first < 0 ? 0 : first);
		return;
	}

	int boneditor = nextUsefulLine(val - 1, this);
	if (val == -1 && breakpoint > -1) {  // step forward
		boneditor = nextUsefulLine(breakpoint - 1, this);
		breakpoint = nextUsefulLine(breakpoint, this);
	} else if (breakpoint == nextUsefulLine(val, this)) {  // click on same line: toggle off
		breakpoint = -1;
	} else if (val > -1) {
		breakpoint = nextUsefulLine(boneditor, this);
	}
	if (breakpoint > -1) SendEditor(SCI_MARKERADD, boneditor, IDM_DOT_MARKER);
}
#pragma endregion breakpoint

#pragma region lua_style
void fl_scintilla::set_lua() {
	auto S = [this](int msg, uptr_t w = 0, sptr_t l = 0) { return SendEditor(msg, w, l); };
	auto str = [](const char* s) { return (sptr_t)s; };
	auto prop = [&](const char* k, const char* v) { S(SCI_SETPROPERTY, (uptr_t)k, (sptr_t)v); };
	// keyword list + optional style colour/underline
	auto words = [&](int set, const char* list, int style, int fore, bool underline = false) {
		S(SCI_SETKEYWORDS, set, str(list));
		S(SCI_STYLESETFORE, style, fore);
		if (underline) S(SCI_STYLESETUNDERLINE, style, true);
	};

	const char* font = floaded.c_str();
#if defined(__EMSCRIPTEN__)
	const int size = 17;
#else
	const int size = 9;
#endif
	comment = "--";

	S(SCI_SETCODEPAGE, SC_CP_UTF8);  // always when opening a new file
	S(SCI_SETLEXER, SCLEX_LUA);
	for (int i = 0; i < STYLE_LASTPREDEFINED; ++i) {
		S(SCI_STYLESETFONT, i, str(font));
		S(SCI_STYLESETSIZE, i, size);
	}
	S(SCI_STYLESETFORE, STYLE_DEFAULT, RGB(0, 0, 0));
	S(SCI_SETEXTRAASCENT, -2);
	S(SCI_SETEXTRADESCENT, -2);

	words(0, "function end if then local print for do while break return until else in elseif true false goto require", SCE_LUA_WORD, RGB(0, 0, 255));
	words(2, "Origin Part", SCE_LUA_WORD3, RGB(180, 40, 40), true);
	words(3, "Clone Offset Pl Extrude Rotatelx Rotately Rotatelz Movel Common Subtract Fuse Circle Dup Copy_placement Revolution", SCE_LUA_WORD4, RGB(0, 150, 80), true);
	for (int st : {SCE_LUA_COMMENT, SCE_LUA_COMMENTLINE, SCE_LUA_COMMENTDOC}) S(SCI_STYLESETFORE, st, 0x00008000);

	// margins: 0 = symbols, 1 = breakpoints (clickable), 2 = line numbers, 3 = folding
	S(SCI_SETMARGINTYPEN, 0, SC_MARGIN_SYMBOL);
	S(SCI_SETMARGINSENSITIVEN, 1, 1);
	S(SCI_SETMARGINTYPEN, 2, SC_MARGIN_NUMBER);
	S(SCI_SETMARGINWIDTHN, 2, 15);
	S(SCI_SETMARGINSENSITIVEN, 2, 1);
	S(SCI_STYLESETFONT, STYLE_LINENUMBER, str(font));
	S(SCI_STYLESETSIZE, STYLE_LINENUMBER, size - 2);

	S(SCI_SETTABWIDTH, 4);
	prop("fold", "1");
	prop("fold.compact", "0");
	prop("fold.by.indentation", "1");
	S(SCI_SETMARGINTYPEN, MARGIN_FOLD_INDEX, SC_MARGIN_SYMBOL);
	S(SCI_SETMARGINMASKN, MARGIN_FOLD_INDEX, SC_MASK_FOLDERS);
	S(SCI_SETMARGINWIDTHN, MARGIN_FOLD_INDEX, 11);
	S(SCI_SETMARGINSENSITIVEN, MARGIN_FOLD_INDEX, true);
	static const int foldMarkers[][2] = {
		{SC_MARKNUM_FOLDER, SC_MARK_CIRCLEPLUS},
		{SC_MARKNUM_FOLDEROPEN, SC_MARK_ARROW},
		{SC_MARKNUM_FOLDEREND, SC_MARK_CIRCLEPLUSCONNECTED},
		{SC_MARKNUM_FOLDEROPENMID, SC_MARK_CIRCLEMINUSCONNECTED},
		{SC_MARKNUM_FOLDERMIDTAIL, SC_MARK_TCORNERCURVE},
		{SC_MARKNUM_FOLDERSUB, SC_MARK_VLINE},
		{SC_MARKNUM_FOLDERTAIL, SC_MARK_LCORNERCURVE}};
	for (auto& m : foldMarkers) S(SCI_MARKERDEFINE, m[0], m[1]);
	for (int m : {SC_MARKNUM_FOLDERSUB, SC_MARKNUM_FOLDERMIDTAIL, SC_MARKNUM_FOLDERTAIL}) S(SCI_MARKERSETBACK, m, 0xa0a0a0);
	S(SCI_SETFOLDFLAGS, 16 | 4);

	S(SCI_SETCARETLINEVISIBLE, 1);
	S(SCI_SETCARETLINEBACK, 0xb0ffff);
	S(SCI_SETCARETPERIOD, 600);
	S(SCI_SETFOCUS, 1);

	S(SCI_SETWRAPMODE, SC_WRAP_WORD);
	S(SCI_SETWRAPVISUALFLAGS, SC_WRAPVISUALFLAG_END);
	S(SCI_SETWRAPINDENTMODE, SC_WRAPINDENT_INDENT);
}
#pragma endregion lua_style

#pragma region files
// Switches the editor to `path`, loading it into its own Scintilla document the first time.
void setscint(fl_scintilla* ed, string path) {
	if (!ed->allow) return;
	set_access_time(path, time(0));
	loading = 1;

	sfiles& f = files[path];
	if (!f.p) {  // first time: create a document and load the file
		if (FILE* fp = fopen(path.c_str(), "rb")) {
			fclose(fp);
			sptr_t p = ed->SendEditor(SCI_GETDOCPOINTER, 0, 0);
			ed->SendEditor(SCI_ADDREFDOCUMENT, 0, p);  // keep the previous document alive
			p = ed->SendEditor(SCI_CREATEDOCUMENT, 0, 0);
			ed->SendEditor(SCI_SETDOCPOINTER, 0, p);

			ed->SendEditor(SCI_SETUNDOCOLLECTION, 0, 0);  // no undo while loading
			std::ifstream in(path);
			if (in.is_open()) {
				std::stringstream buf;
				buf << in.rdbuf();
				ed->SendEditor(SCI_SETTEXT, 0, (sptr_t)buf.str().c_str());
			}
			ed->SendEditor(SCI_SETSEL, 0, 0);
			ed->SendEditor(SCI_SETUNDOCOLLECTION, 1, 0);
			ed->SendEditor(SCI_SETSAVEPOINT, 0, 0);
			f.p = ed->SendEditor(SCI_GETDOCPOINTER, 0, 0);
		}
	} else {  // already loaded: just switch back
		ed->SendEditor(SCI_SETDOCPOINTER, 0, f.p);
		Fl::focus(ed);
	}

	ed->curr_file_pointer = f.p;
	ed->filename = path;
	ed->set_lua();
	ed->apply_fold();

	// restore scroll + caret, then scroll so the caret line sits near the top
	const uptr_t caret = ed->filescaret[f.p];
	ed->SendEditor(SCI_SETFIRSTVISIBLELINE, ed->filesfirstline[f.p], 0);
	ed->SendEditor(SCI_SETANCHOR, caret, 0);
	ed->SendEditor(SCI_SETCURRENTPOS, caret, 0);
	const int line = ed->SendEditor(SCI_LINEFROMPOSITION, caret);
	ed->SendEditor(SCI_ENSUREVISIBLE, line);
	const int delta = ed->SendEditor(SCI_VISIBLEFROMDOCLINE, line) - ed->SendEditor(SCI_GETFIRSTVISIBLELINE);
	if (delta) ed->SendEditor(SCI_LINESCROLL, 0, delta - 2);
	ed->take_focus();

	// notifications stay muted briefly so the load itself doesn't count as an edit
	std::thread([] { sleepms(300); loading = 0; }).detach();
}

// Regular files of `path` with modified/access times
// std::vector<_FileEntry> fl_scintilla::list_files_in_dir(const std::string path) {
// 	std::vector<_FileEntry> entries;
// 	if (!fs::exists(path)) return entries;

// 	for (const auto& entry : fs::directory_iterator(path)) {
// 		if (!entry.is_regular_file()) continue;
// 		auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
// 			entry.last_write_time() - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
// 		entries.push_back({entry.path().filename().string(), std::chrono::system_clock::to_time_t(sctp), get_last_access(entry.path())});
// 	}
// 	return entries;
// }
std::vector<_FileEntry> fl_scintilla::list_files_in_dir(const std::string path) {
	std::vector<_FileEntry> entries;
	std::error_code ec;
	if (!fs::exists(path, ec) || !fs::is_directory(path, ec)) return entries;

	for (const auto& entry : fs::directory_iterator(path, fs::directory_options::skip_permission_denied, ec)) {
		if (ec) continue;
		if (!entry.is_directory(ec) || ec) continue;

		auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
			entry.last_write_time(ec) - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
		entries.push_back({
			entry.path().filename().string(),
			std::chrono::system_clock::to_time_t(sctp),
			get_last_access(entry.path())
		});
	}
	return entries;
}

#pragma endregion files
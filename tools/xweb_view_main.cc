// The engine's own window as a program (xwebview): xweb_view.cc is compiled once, for
// this and for the Browser.
int webViewMain(int argc, char** argv);   // xweb_view.cc

int main(int argc, char** argv) { return webViewMain(argc, argv); }

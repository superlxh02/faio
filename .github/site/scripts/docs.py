#!/usr/bin/env python3
"""Build and preview the same static site locally and on GitHub Actions."""
import argparse
from functools import partial
from hashlib import sha256
from html import escape
from html.parser import HTMLParser
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from threading import Thread
import time
from urllib.parse import unquote, urlsplit

SOURCE = Path(__file__).resolve().parent.parent
ROOT = SOURCE.parent.parent
SITE = ROOT / "target/site"
WORK = ROOT / "target/docs"
MERMAID = WORK / "node_modules/mermaid/dist/mermaid.min.js"
HIGHLIGHTER = WORK / "node_modules/@highlightjs/cdn-assets"


def run(*args):
    subprocess.run(args, cwd=ROOT, check=True)


def require_tools():
    missing = [name for name in ("mdbook", "npm", "doxygen") if not shutil.which(name)]
    if missing:
        raise RuntimeError("缺少工具：" + ", ".join(missing) + "。请参考 .github/site/README.md 安装。")


def setup():
    require_tools()
    WORK.mkdir(parents=True, exist_ok=True)
    for manifest in ("package.json", "package-lock.json"):
        shutil.copyfile(SOURCE / manifest, WORK / manifest)
    run("npm", "ci", "--prefix", str(WORK), "--ignore-scripts", "--no-audit", "--no-fund")
    run("mdbook", "--version")


CPP_KEYWORDS = (
    "using|namespace|const|constexpr|static|struct|class|enum|template|typename|"
    "while|for|if|else|switch|case|break|continue|return|true|false|nullptr|"
    "new|delete|noexcept|override|final|inline|operator|this|try|catch|throw|import|export|module"
)
CPP_TYPES = (
    "int|long|short|char|bool|void|auto|float|double|unsigned|signed|size_t|"
    "uint8_t|uint16_t|uint32_t|uint64_t|int8_t|int16_t|int32_t|int64_t"
)
CPP_TOKEN = re.compile(
    r"""(?P<comment>//[^\n]*)
    |(?P<string>"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*')
    |(?P<include>(?<=\#include)[ \t]*<[^>\n]+>)
    |(?P<preproc>\#[ \t]*[a-z_]+)
    |(?P<async>\bco_(?:await|return|yield)\b)
    |(?P<keyword>\b(?:%s)\b)
    |(?P<type>\b(?:%s)\b)
    |(?P<number>\b\d[\d']*(?:\.\d+)?(?:ms|us|ns|s|min|h|u|ul|ull|l|f)?\b)
    |(?P<namespace>\b[A-Za-z_]\w*(?=\s*::))
    |(?P<type2>\b[A-Z]\w*(?=\s*<))
    |(?P<function>\b[A-Za-z_]\w*(?=\s*(?:<[^<>;()]*>)?\())
    """ % (CPP_KEYWORDS, CPP_TYPES),
    re.X,
)


def highlight_cpp(source):
    """Tokenise C++ into spans. Text content is unchanged; only classes are added."""
    rendered = []
    last = 0
    for match in CPP_TOKEN.finditer(source):
        rendered.append(escape(source[last:match.start()]))
        kind = match.lastgroup
        text = match.group()
        if kind == "include":
            rendered.append(escape(text[: len(text) - len(text.lstrip())]))
            text = text.lstrip()
        kind = {"type2": "type", "async": "keyword async"}.get(kind, kind)
        rendered.append(f'<span class="{kind}">{escape(text)}</span>')
        last = match.end()
    rendered.append(escape(source[last:]))
    return '<pre><code>' + "".join(rendered) + '</code></pre>'


def strip_cpp_comments(source):
    """Remove comments and extra blank lines from a C++ file for the homepage."""
    text = re.sub(r"/\*[\s\S]*?\*/", "", source)
    lines = []
    for line in text.splitlines():
        code = []
        quote = ""
        index = 0
        while index < len(line):
            char = line[index]
            if quote:
                code.append(char)
                if char == "\\" and index + 1 < len(line):
                    code.append(line[index + 1])
                    index += 2
                    continue
                if char == quote:
                    quote = ""
            elif char in "\"'":
                quote = char
                code.append(char)
            elif char == "/" and line[index:index + 2] == "//":
                break
            else:
                code.append(char)
            index += 1
        cleaned = "".join(code).rstrip()
        if cleaned:
            lines.append(cleaned)
        elif lines and lines[-1]:
            lines.append("")
    while lines and not lines[-1]:
        lines.pop()
    return "\n".join(lines)


def inject_homepage_code(homepage, marker, source):
    """Replace a preview snippet with code generated from the current example."""
    start = f"<!-- {marker} -->"
    end = f"<!-- /{marker} -->"
    if (homepage.count(start) != 1 or homepage.count(end) != 1
            or homepage.index(start) > homepage.index(end)):
        raise RuntimeError(f"首页代码区标记无效：{marker}")
    return re.sub(
        re.escape(start) + r".*?" + re.escape(end),
        lambda _: highlight_cpp(strip_cpp_comments(source)),
        homepage, count=1, flags=re.S,
    )


def build_book(destination):
    lock = WORK / "package-lock.json"
    if (not MERMAID.is_file() or not HIGHLIGHTER.is_dir() or not lock.is_file()
            or lock.read_bytes() != (SOURCE / "package-lock.json").read_bytes()):
        setup()
    # Override mdBook's bundled highlighter with locally installed languages for
    # C++, shell, PowerShell, CMake and diagrams. Keep mdBook's legacy call API.
    shutil.copyfile(SOURCE / "book.toml", WORK / "book.toml")
    additions = WORK / "theme"
    additions.mkdir(exist_ok=True)
    for name in ("book.css", "book.js"):
        shutil.copyfile(SOURCE / "theme" / name, additions / name)
    # Only these generated overrides belong in mdBook's built-in theme directory.
    theme = WORK / "mdbook-theme"
    theme.mkdir(exist_ok=True)
    pieces = [(HIGHLIGHTER / "highlight.min.js").read_text(encoding="utf-8")]
    pieces.extend((HIGHLIGHTER / f"languages/{language}.min.js").read_text(encoding="utf-8") for language in ("cmake", "powershell"))
    pieces.append("hljs.registerLanguage('mermaid', () => ({contains:[], disableAutodetect:true})); hljs.highlightBlock = element => hljs.highlightElement(element);")
    (theme / "highlight.js").write_text("\n".join(pieces), encoding="utf-8")
    shutil.copyfile(SOURCE / "assets/favicon.svg", theme / "favicon.svg")
    run("mdbook", "build", str(WORK), "--dest-dir", str(destination))
    inject_book_nav(destination)


def inject_book_nav(destination):
    """Write the top navigation into each page so it is present before scripts run.

    The navigation is fixed above mdBook's menu bar, which the stylesheet offsets
    by the same height. Rendering it from JavaScript left that strip empty while
    diagrams were still loading, so scrolled text passed above the menu bar.
    """
    for page in destination.rglob("*.html"):
        if page.name in ("print.html", "404.html"):
            continue
        root = "../" * (len(page.relative_to(destination).parts) - 1)
        site = root + "../"
        nav = (
            '<nav class="faio-book-nav" aria-label="faio 导航">'
            f'<a class="faio-book-brand" href="{site}"><img src="{site}assets/favicon.svg" alt="">faio</a>'
            '<span class="nav-label">使用文档</span>'
            f'<a href="{root}getting-started.html">快速开始</a>'
            f'<a href="{root}learn-faio.html">认识 faio</a>'
            f'<a href="{root}api/index.html">API 介绍</a>'
            f'<a href="{site}api/index.html">API 查询</a>'
            '<a href="https://github.com/superlxh02/faio">GitHub ↗</a>'
            "</nav>"
        )
        html = page.read_text(encoding="utf-8")
        if "faio-book-nav" in html:
            continue
        page.write_text(html.replace("<body>", "<body>\n" + nav, 1), encoding="utf-8")


def build():
    require_tools()
    check_public_api()
    output = WORK / "staging"
    shutil.rmtree(output, ignore_errors=True)
    output.mkdir(parents=True)
    build_book(output / "book")
    check_public_api(output / "book/api")
    shutil.copytree(SOURCE / "assets", output / "assets", dirs_exist_ok=True)
    quickstart = (ROOT / "examples/quickstart.cpp").read_text(encoding="utf-8")
    tcp_echo_server = (ROOT / "examples/net/tcp/tcp_echo_server.cpp").read_text(encoding="utf-8")
    homepage = (SOURCE / "index.html").read_text(encoding="utf-8")
    homepage = inject_homepage_code(homepage, "QUICKSTART_CODE", quickstart)
    homepage = inject_homepage_code(homepage, "TCPSERVER_CODE", tcp_echo_server)
    (output / "index.html").write_text(homepage, encoding="utf-8")
    (output / ".nojekyll").touch()
    (output / "404.html").write_text('''<!doctype html><html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>页面未找到 · faio</title><style>body{background:#090b11;color:#b7c8eb;font:18px/1.8 system-ui;max-width:640px;margin:18vh auto;padding:24px}a{color:#8daeff}</style><h1>404 / 这条路径暂未连接。</h1><p>请检查地址，或使用浏览器返回上一页。</p><p><a href="https://superlxh02.github.io/faio/">返回 faio 首页 →</a></p></html>''', encoding="utf-8")
    shutil.rmtree(output / "book/.obsidian", ignore_errors=True)
    shutil.copyfile(ROOT / "LICENSE", output / "assets/LICENSE.txt")
    shutil.copyfile(WORK / "node_modules/mermaid/LICENSE", output / "book/mermaid-LICENSE.txt")
    shutil.copyfile(HIGHLIGHTER / "LICENSE", output / "book/highlight-LICENSE.txt")
    run(sys.executable, str(SOURCE / "scripts/api_reference.py"), "--build")
    check_public_api(output / "api")
    check_links(output)
    previous = WORK / "previous"
    shutil.rmtree(previous, ignore_errors=True)
    if SITE.exists():
        SITE.rename(previous)
    output.rename(SITE)
    shutil.rmtree(previous, ignore_errors=True)
    print(f"\n网站已构建：{SITE}", flush=True)


class Links(HTMLParser):
    def __init__(self):
        super().__init__()
        self.targets = []
        self.anchors = set()

    def handle_starttag(self, tag, attrs):
        for name, value in attrs:
            if name == "id" or (tag == "a" and name == "name"):
                self.anchors.add(value)
            if value and ((tag in ("a", "link") and name == "href") or (tag in ("script", "img", "iframe") and name == "src")):
                self.targets.append((tag, value))


def check_public_api(directory=None):
    """The API reference is an explicitly curated user-facing surface."""
    pattern = "*.html" if directory is not None else "*.md"
    directory = directory or ROOT / "docs/api"
    for path in directory.glob(pattern):
        source = path.read_text(encoding="utf-8")
        if re.search(r"\bdetail(?:::|/)|/include/faio/detail|api/files\.html", source):
            raise RuntimeError(f"公开 API 文档引用了实现接口：{path.relative_to(ROOT)}")


def check_links(directory=SITE):
    failures = set()
    pages = list(directory.rglob("*.html"))
    if not pages:
        raise RuntimeError("没有找到构建产物，请先执行 build。")
    parsed = {}
    for page in pages:
        parser = Links()
        parser.feed(page.read_text(encoding="utf-8"))
        parsed[page.resolve()] = parser
    script_hashes = {}
    for page in pages:
        relative_page = page.relative_to(directory)
        page_scripts = {}
        for tag, target in parsed[page.resolve()].targets:
            parts = urlsplit(target)
            if parts.scheme or parts.netloc:
                continue
            if parts.path.startswith("/"):
                failures.add(f"{page.relative_to(directory)} → {target} (不支持项目子路径)")
                continue
            path = (page.parent / unquote(parts.path)).resolve() if parts.path else page.resolve()
            if path.is_dir():
                path = path / "index.html"
            if not path.is_file() and not (path.is_dir() and (path / "index.html").is_file()):
                failures.add(f"{page.relative_to(directory)} → {target}")
            elif parts.fragment and path in parsed and unquote(parts.fragment) not in parsed[path].anchors:
                failures.add(f"{page.relative_to(directory)} → {target} (锚点不存在)")
            elif tag == "script" and relative_page.parts[0] == "book":
                if path not in script_hashes:
                    script_hashes[path] = sha256(path.read_bytes()).digest()
                digest = script_hashes[path]
                if digest in page_scripts:
                    failures.add(f"{relative_page} 重复加载相同脚本：{page_scripts[digest]} 与 {target}")
                page_scripts[digest] = target
    if failures:
        raise RuntimeError("站内链接或资源检查失败：\n" + "\n".join(sorted(failures)[:60]))
    print(f"已检查 {len(pages)} 个 HTML 页面的站内链接、锚点与资源。", flush=True)


def fingerprint():
    files = []
    for directory in (ROOT / "docs", SOURCE, ROOT / "include", ROOT / "examples"):
        for current, directories, names in os.walk(directory):
            directories[:] = [name for name in directories if name not in ("node_modules", ".obsidian", "__pycache__")]
            files.extend(Path(current) / name for name in names)
    return tuple((str(path), path.stat().st_mtime_ns) for path in sorted(files))


def serve(port):
    build()
    handler = partial(SimpleHTTPRequestHandler, directory=str(SITE))
    server = ThreadingHTTPServer(("127.0.0.1", port), handler)
    Thread(target=server.serve_forever, daemon=True).start()
    print(f"Local: http://127.0.0.1:{port}/", flush=True)
    print("监听文档、页面、头文件和例程变更；构建完成后刷新浏览器。Ctrl+C 退出。", flush=True)
    previous = fingerprint()
    try:
        while True:
            time.sleep(1)
            current = fingerprint()
            if current != previous:
                previous = current
                print("\n检测到修改，重新构建…", flush=True)
                try:
                    build()
                except (RuntimeError, subprocess.CalledProcessError) as error:
                    print(f"构建失败：{error}", file=sys.stderr, flush=True)
    except KeyboardInterrupt:
        pass
    finally:
        server.shutdown()
        server.server_close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("setup", "build", "check", "serve"))
    parser.add_argument("--port", type=int, default=8000)
    args = parser.parse_args()
    try:
        if args.command == "setup":
            setup()
        elif args.command == "build":
            build()
        elif args.command == "check":
            check_links()
        else:
            serve(args.port)
    except (RuntimeError, OSError, subprocess.CalledProcessError) as error:
        print(f"错误：{error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

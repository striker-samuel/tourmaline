"""Tourmaline first-run project wizard (Windows GUI, Linux CLI).

Uses the native Project executable for project identity.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys

ROOT = (Path(sys.executable).resolve().parent if getattr(sys, "frozen", False)
        else Path(__file__).resolve().parents[1])
sys.path.insert(0, str(ROOT))
from tools import project_init


def create_project(name, destination, project_exe=None):
    args = ["--name", name, "--path", str(destination), "--readme", "--gitignore"]
    if project_exe:
        args += ["--project-exe", str(project_exe)]
    planned = project_init.plan(project_init.parser().parse_args(args))
    # Never create an incomplete project when the required native executable is absent.
    if not Path(planned["native_command"][0]).is_file():
        raise RuntimeError("Project executable not found. Build Tourmaline or select Project.exe.")
    if project_init.main(args) != 0:
        raise RuntimeError("Native Project initialization failed. See error output.")
    project = Path(planned["root"])
    (project / "content").mkdir(exist_ok=True)
    return project


def gui():
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk

    window = tk.Tk()
    window.title("Tourmaline - New Project Setup")
    window.geometry("760x300")
    window.columnconfigure(1, weight=1)
    fields = {}
    rows = [
        ("name", "Project name", "My Game"),
        ("destination", "Project directory", str(Path.home() / "TourmalineProjects" / "MyGame")),
        ("project_exe", "Project.exe (native CLI)", str(
            ROOT / "Project.exe" if getattr(sys, "frozen", False) else
            ROOT / "out" / "build" / "x64-Release" / "Project.exe")),
    ]
    tk.Label(window, text="Create a Tourmaline project",
             font=("Segoe UI", 13, "bold")).grid(row=0, column=0, columnspan=3,
                                                 sticky="w", padx=16, pady=18)
    for index, (key, title, default) in enumerate(rows, start=1):
        var = tk.StringVar(value=default)
        fields[key] = var
        tk.Label(window, text=title).grid(row=index, column=0, sticky="w", padx=16, pady=7)
        ttk.Entry(window, textvariable=var).grid(
            row=index, column=1, sticky="ew", pady=7)
        if key in ("destination", "project_exe"):
            picker = (filedialog.askopenfilename if key == "project_exe" else
                      filedialog.askdirectory)
            ttk.Button(window, text="Browse", command=lambda v=var, fn=picker:
                       v.set(fn() or v.get())).grid(row=index, column=2, padx=10)

    def submit():
        try:
            options = {key: val.get().strip() for key, val in fields.items()}
            project = create_project(options["name"], options["destination"],
                                     options["project_exe"] or None)
        except Exception as exc:
            messagebox.showerror("Setup failed", str(exc))
            return
        messagebox.showinfo("Project created",
                            f"Project: {project}\nSee the project README for next steps.")
        window.destroy()

    ttk.Button(window, text="Create project", command=submit).grid(
        row=4, column=0, columnspan=3, pady=16)
    window.mainloop()


def main(argv=None):
    parser = argparse.ArgumentParser(description="Tourmaline first-run project setup")
    parser.add_argument("--terminal", action="store_true",
                        help="script-based setup (Linux/headless)")
    parser.add_argument("--name")
    parser.add_argument("--path")
    parser.add_argument("--mode", choices=("none",), help=argparse.SUPPRESS)
    parser.add_argument("--project-exe")
    args = parser.parse_args(argv)
    if not args.name and not args.path and not args.terminal:
        gui()
        return 0
    if args.terminal and not args.name and not args.path:
        args.name = input("Project name: ").strip()
        args.path = input("Project directory: ").strip()
        native = input("Project executable path (blank to autodetect): ").strip()
        if native:
            args.project_exe = native
    if not args.name or not args.path:
        parser.error("--name and --path are required for CLI setup")
    try:
        project = create_project(args.name, args.path, args.project_exe)
        print(json.dumps({"project": str(project), "mode": "none"}, indent=2))
        return 0
    except (OSError, ValueError, RuntimeError, project_init.InitError) as exc:
        print(f"setup failed: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())

# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Command-line to wire-format checks. The socket harness tests delivery."""
import contextlib
import io
import json
import os
from pathlib import Path
import sys
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import editor_tcp


class EditorClientTests(unittest.TestCase):
    def test_name_preference(self):
        hint = editor_tcp.name_affinity("Paint", "myhost", "editor")
        self.assertRegex(hint, r"^[a-f0-9]{16}$")
        self.assertEqual(hint, editor_tcp.name_affinity("PAINT", "MyHost ", "Editor"))
        self.assertNotEqual(hint, editor_tcp.name_affinity("paint", "myhost", "preview"))
        self.assertNotEqual(hint, editor_tcp.name_affinity("paint", "other", "editor"))
        self.assertNotEqual(hint, editor_tcp.name_affinity("pa", "intmyhost", "editor"))
        client = Mock()
        client.request.return_value = "v2 ok authenticated"
        editor_tcp.Client.authenticate(client, "b" * 64, client="paint", host="myhost", session="editor")
        client.request.assert_called_once_with("v2 auth " + "b" * 64 + " " + hint)


    def invoke(self, args, expected):
        with patch.object(editor_tcp, "Client") as start, \
                patch.object(sys, "argv", ["editor_tcp.py", "1234", *(args.split() if isinstance(args, str) else args)]), \
                patch.dict(os.environ, TOURMALINE_EDITOR_TCP_TOKEN="a" * 64), \
                contextlib.redirect_stdout(io.StringIO()) as output:
            client = start.return_value.__enter__.return_value
            client.request.return_value = expected[:2] + " ok reply"
            self.assertEqual(editor_tcp.main(), 0)
            start.assert_called_once_with(1234)
            client.request.assert_called_once_with(expected)
            if expected.startswith("v1 "):
                client.authenticate.assert_not_called()
            else:
                client.authenticate.assert_called_once_with("a" * 64)
            self.assertNotIn("a" * 64, output.getvalue())

    def test_notes(self):
        client = Mock()
        status = "v2 ok scene=7 rev=8 total=1 dirty=0 conflict=0"
        first = "v2 ok scene=7 rev=8 index=0 kind=hint xyz=1,2,-3 next=6 text=Caf%C3%A9%0A"
        last = "v2 ok scene=7 rev=8 index=0 kind=hint xyz=1,2,-3 next=0 text=west"
        client.request.side_effect = [status, first, last, status]
        self.assertEqual(editor_tcp.inspect_notes(client, 7)["notes"],
                         [dict(index=0, kind="hint", point=[1, 2, -3], text="Café\nwest")])
        self.assertEqual(client.request.call_args_list[2].args, ("v2 notes 7 get 8 0 6",))
        client.request.side_effect = [status, first, last, status.replace("rev=8", "rev=9")]
        with self.assertRaisesRegex(ValueError, "changed"):
            editor_tcp.inspect_notes(client, 7)
        client.request.side_effect = [status, first.replace("next=6", "next=4")]
        with self.assertRaisesRegex(ValueError, "chunk"):
            editor_tcp.inspect_notes(client, 7)

    def test_prefab(self):
        for command in ("prefab 7 0", "prefab 7 0 row 2", "prefab 7 1 layer 2",
                        "prefab 7 1 apply 2 all", "prefab 7 1 revert 1",
                        "prefab 7 1 variant Hill-Guard empty", "prefab 7 0 variant West all"):
            self.invoke(command, "v2 " + command)
        for arguments in ("0 variant ../escape all", "0 layer 0", "0 apply 1", "0 revert 0",
                          "0 variant clone", "0 apply 2 empty", "0 row 4294967295"):
            with patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "prefab", "7", *arguments.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_linked_game(self):
        for command in ("game 7", "game 7 status", "game 7 play 1", "game 7 replay 3 520003",
                        "game 7 restart", "game 7 stop"):
            self.invoke(command, "v2 " + command)

    def test_work(self):
        self.invoke("work", "v2 work")
        client = editor_tcp.Client.__new__(editor_tcp.Client)
        opened = "v2 ok scene=7 mode=active session=2 project=4 cursor=0"
        ended = "v2 ok scene=8 mode=none session=2 project=4 cursor=0"
        client.request = Mock(side_effect=[opened, "v2 ok scene=8", "v2 error no_world", ended])
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(editor_tcp.block(client, 7, "active",
                ["workspace {scene} graph", "workspace {scene}", "clear {scene}"]), 1)
        self.assertEqual([x.args[0] for x in client.request.call_args_list], [
            "v2 start 7 active", "v2 workspace 7 graph", "v2 workspace 8", "v2 end"])
        client.request = Mock(side_effect=["v2 error locked"])
        with self.assertRaisesRegex(ValueError, "locked"), client.work(7):
            self.fail()
        client.request.assert_called_once()
        client.request = Mock(side_effect=[opened.replace("active", "background"), ended])
        with self.assertRaisesRegex(ValueError, "framing"):
            editor_tcp.block(client, 7, "background", ["end"])
        self.assertEqual(client.request.call_args.args[0], "v2 end")
        client.request = Mock(side_effect=[opened, "v2 error work_lost"])
        client.socket, client.stream = Mock(), Mock()
        with self.assertRaisesRegex(ValueError, "work_lost"), client.work(7):
            pass
        client.socket.close.assert_called_once()

    def test_commands(self):
        for command, wire in (
            ("status", "v1 editor.status"),
            ("state", "v2 state"),
            ("panel 3 outliner", "v2 panel 3 outliner"),
            ("ground 3 55 origin", "v2 ground 3 55 origin"),
            ("ground 3 57 contact", "v2 ground 3 57 contact"),
            ("snap 3 contact -.02 --surface bed", "v2 snap 3 contact -0.02 bed"),
            ("ground 3 58 base", "v2 ground 3 58 base"),
            ("snap 3 origin", "v2 snap 3 origin"),
            ("snap 3 origin --surface field --embed 39", "v2 snap 3 origin 0.0 39.0 field"),
            ("ground 3 55 origin --surface bed", "v2 ground 3 55 origin bed"),
            ("ground 3 58 base --surface field", "v2 ground 3 58 base field"),
            ("snap 3 base -.125", "v2 snap 3 base -0.125"),
            ("snap 3 origin --embed 39", "v2 snap 3 origin 0.0 39.0"),
            ("snap 3 base .2 --embed 12.5", "v2 snap 3 base 0.2 12.5"),
            ("tool 3 sculpt", "v2 tool 3 sculpt"),
            ("brush 3", "v2 brush 3"),
            ("brush 3 strength .12", "v2 brush 3 strength 0.12"),
            ("brush 3 onion 1", "v2 brush 3 onion 1.0"),
            ("brush 3 fit 0", "v2 brush 3 fit 0.0"),
            ("brush 3 layer density", "v2 brush 3 layer density"),
            ("brush 3 orientation 1 -180", "v2 brush 3 orientation 1 -180"),
            ("brush 3 depth 1.75 -1", "v2 brush 3 depth 1.75 -1"),
            ("brush 3 focus -.95", "v2 brush 3 focus -.95"),
            ("brush 3 invert 1", "v2 brush 3 invert 1"),
            ("brush 3 reset_tip", "v2 brush 3 reset_tip"),
            ("footprint 3 -415 -8801", "v2 footprint 3 dab -415.0 -8801.0 1.0"),
            ("footprint 3 --type rake -1 0 --pressure .2", "v2 footprint 3 rake -1.0 0.0 0.2"),
            ("brush 3 tip", "v2 brush 3 tip"),
            ("brush 3 presets", "v2 brush 3 presets"),
            ("brush 3 presets 5", "v2 brush 3 presets 5"),
            (["brush", "3", "preset", "Clay Buildup"], "v2 brush 3 preset Clay%20Buildup"),
            (["brush", "3", "preset", "A%=\u00e9"], "v2 brush 3 preset A%25%3D%C3%A9"),
            ("brush 3 pressure 1 0", "v2 brush 3 pressure 1 0"),
            ("brush 3 gesture drag_size", "v2 brush 3 gesture drag_size"),
            ("brush 3 profile bell", "v2 brush 3 profile bell"),
            ("brush 3 alpha off", "v2 brush 3 alpha off"),
            ("brush 3 test -415 -8801", "v2 brush 3 test -415.0 -8801.0"),
            ("brush 3 op ecotope", "v2 brush 3 op ecotope"),
            ("brush 3 ops density 3", "v2 brush 3 ops density 3"),
            ("brush 3 op coverage game.dry-1", "v2 brush 3 op coverage game.dry-1"),
            ("brush 3 filters", "v2 brush 3 filters"),
            ("brush 3 elevation -512 1000", "v2 brush 3 elevation -512.0 1000.0"),
            ("brush 3 slope 0", "v2 brush 3 slope 0.0"),
            ("brush 3 slope off", "v2 brush 3 slope off"),
            ("brush 3 elevation off", "v2 brush 3 elevation off"),
            ("brush 3 history", "v2 brush 3 history"),
            ("brush 3 inputs", "v2 brush 3 inputs"),
            ("brush 3 pick -415 -8801", "v2 brush 3 pick -415.0 -8801.0"),
            ("brush 3 weights .7 0 1", "v2 brush 3 weights 0.7 0.0 1.0"),
            ("brush 3 targets .1 .8", "v2 brush 3 targets 0.1 0.8"),
            ("brush 3 rows 2", "v2 brush 3 rows 2"),
            ("brush 3 rows 1 4 .75", "v2 brush 3 rows 1 4 0.75"),
            ("paint 3 --type smooth 1 2 3 4", "v2 paint 3 smooth 1.0 2.0 3.0 4.0"),
            ("brush 3 hardness .6", "v2 brush 3 hardness 0.6"),
            ("paint 3 --type lower --path -1 2 0 -2 -1 .6 0 2 1",
             "v2 paint 3 lower path -1,2,0 -2,-1,0.6 0,2,1"),
            ("stroke 3 --path .3 .51 1 .7 .59 .25", "v2 stroke 3 line path 0.3,0.51,1 0.7,0.59,0.25"),
            ("stroke 3 --type dab --path .3 .51 0", "v2 stroke 3 dab path 0.3,0.51,0"),
            ("stroke 3 --type dab .3 .51", "v2 stroke 3 dab 0.3 0.51"),
            ("paint 3 --type lower -415 -8801 -375 -8801",
             "v2 paint 3 lower -415.0 -8801.0 -375.0 -8801.0"),
            ("undo 3 scatter", "v2 undo 3 scatter"),
            ("rotate 3 55 0 -90 0", "v2 rotate 3 55 0.0 -90.0 0.0"),
            ("particle 3", "v2 particle 3"),
            ("particle 3 stage camera -15 30 7", "v2 particle 3 stage camera -15 30 7"),
            ("particle 3 motion 2 skinned", "v2 particle 3 motion 2 skinned"),
            ("particle 3 motion 2 wall", "v2 particle 3 motion 2 wall"),
            ("particle 3 motion 2 delay .2", "v2 particle 3 motion 2 delay .2"),
            ("particle 3 stage pixels", "v2 particle 3 stage pixels"),
            ("effect 3", "v2 effect 3"),
            ("effect 3 reload", "v2 effect 3 reload"),
            ("theme 3", "v2 theme 3"),
            ("theme 3 evergreen", "v2 theme 3 evergreen"),
            ("workspace 3 particles", "v2 workspace 3 particles"),
            ("particle 3 node 2", "v2 particle 3 node 2"),
            ("particle 3 param 4 height -50 12.5", "v2 particle 3 param 4 height -50 12.5"),
            ("exchange 3", "v2 exchange 3"),
            ("exchange 3 export tiff all flip", "v2 exchange 3 export tiff all flip"),
            ("exchange 3 review", "v2 exchange 3 review"),
            ("exchange 3 review photoshop", "v2 exchange 3 review photoshop"),
            ("exchange 3 copy", "v2 exchange 3 copy"),
            ("resolution 3", "v2 resolution 3"),
            ("resolution 3 grid 6144", "v2 resolution 3 grid 6144"),
            ("resolution 3 spacing 5", "v2 resolution 3 spacing 5"),
            ("resolution 3 preset balanced", "v2 resolution 3 preset balanced"),
            ("resolution 3 copy", "v2 resolution 3 copy"),
            ("pages 3", "v2 pages 3"),
            ("pages 3 export", "v2 pages 3 export"),
            ("pages 3 plan terrain 1 4 solar 2 64", "v2 pages 3 plan terrain 1 4 solar 2 64"),
            ("ambience 3", "v2 ambience 3"),
            ("ambience 3 bake 9", "v2 ambience 3 bake 9"),
            (["ambience", "3", "bed", "9", "content/morning wind.wav"],
             "v2 ambience 3 bed 9 content/morning%20wind.wav"),
            ("audio-source 3 2", "v2 audio-source 3 2"),
            ("audio-source 3 2 spatial 1", "v2 audio-source 3 2 spatial 1"),
            ("probe 3", "v2 probe 3"),
            ("probe 3 place 0.25 0.5", "v2 probe 3 place 0.25 0.5"),
            ("layout 3", "v2 layout 3"),
            ("layout 3 quad", "v2 layout 3 quad"),
            ("layout 3 focus", "v2 layout 3 focus"),
            ("layout 3 helpers-main", "v2 layout 3 helpers-main"),
            ("frame 3", "v2 frame 3"),
            ("frame 3 all", "v2 frame 3 all"),
            ("bounds 3", "v2 bounds 3"),
            ("screen 3", "v2 screen 3"),
            ("screen 3 42", "v2 screen 3 42"),
            ("bounds 3 42", "v2 bounds 3 42"),
            ("bounds 3 all", "v2 bounds 3 all"),
            ("matrix 3 42", "v2 matrix 3 42"),
            ("reference 3", "v2 reference 3"),
            ("reference 3 2", "v2 reference 3 2"),
            ("reference 3 0 unload", "v2 reference 3 0 unload"),
            ("reference 3 1 import", "v2 reference 3 1 import"),
            ("reference 3 1 open_prefab", "v2 reference 3 1 open_prefab"),
            ("gizmo 3", "v2 gizmo 3"),
            ("gizmo 3 space local", "v2 gizmo 3 space local"),
            ("gizmo 3 pivot bounds", "v2 gizmo 3 pivot bounds"),
            ("gizmo 3 mode cycle", "v2 gizmo 3 mode cycle"),
            ("gizmo 3 mode scale", "v2 gizmo 3 mode scale"),
            ("children 3 55", "v2 children 3 55 0"),
            ("children 3 55 --cursor 78", "v2 children 3 55 78"),
            ("group 3", "v2 group 3"),
            ("parent 3", "v2 parent 3"),
            ("unparent 3", "v2 unparent 3"),
            ("offset 3 -2 0 1", "v2 offset 3 -2.0 0.0 1.0"),
            ("spin 3 0 1 0 -45", "v2 spin 3 0.0 1.0 0.0 -45.0"),
            ("resize 3 1.5", "v2 resize 3 1.5"),
            ("view 3", "v2 view 3"),
            ("select 3 0", "v2 select 3 0"),
            ("select 3 world", "v2 select 3 world"),
            ("node 3 0", "v2 node 3 0"),
            ("textures 3 19", "v2 textures 3 19"),
            ("render 3", "v2 render 3"),
            ("memory 3", "v2 memory 3"),
            ("memory 3 uploads", "v2 memory 3 uploads"),
            ("thumbnail 3", "v2 thumbnail 3"),
            ("thumbnail 3 show " + "b"*32 + " cube", "v2 thumbnail 3 show " + "b"*32 + " cube"),
            ("thumbnail 3 save " + "c"*32 + " sphere", "v2 thumbnail 3 save " + "c"*32 + " sphere"),
            ("thumbnail 3 close", "v2 thumbnail 3 close"),
            ("levelpages 3 open", "v2 levelpages 3 open"),
            ("levelpages 3 placement", "v2 levelpages 3 placement"),
            ("levelpages 3 shelves " + "c"*32, "v2 levelpages 3 shelves " + "c"*32),
            ("levelpages 3 group-at 7 11", "v2 levelpages 3 group-at 7 11"),
            ("levelpages 3 shelf-at 0", "v2 levelpages 3 shelf-at 0"),
            ("levelpages 3 review-shelf 78 1", "v2 levelpages 3 review-shelf 78 1"),
            ("levelpages 3 share-shelf 79 " + "a"*32, "v2 levelpages 3 share-shelf 79 " + "a"*32),
            ("levelpages 3 apply-shelf 80", "v2 levelpages 3 apply-shelf 80"),
            ("levelpages 3 merge " + "a"*32 + " " + "b"*32,
             "v2 levelpages 3 merge " + "a"*32 + " " + "b"*32),
            ("levelpages 3 position " + "a"*32 + " 42 -3.25 0 1",
             "v2 levelpages 3 position " + "a"*32 + " 42 -3.25 0 1"),
            ("levelpages 3 review-group " + "a"*32 + " -1 0",
             "v2 levelpages 3 review-group " + "a"*32 + " -1 0"),
            (["levelpages", "3", "commit-light", "a"*32, "-1", "0", "Clear path"],
             "v2 levelpages 3 commit-light " + "a"*32 + " -1 0 Clear%20path"),
            ("levelpages 3 commit-group " + "a"*32 + " 44",
             "v2 levelpages 3 commit-group " + "a"*32 + " 44"),
            ("levelpages 3 preview " + "a"*32 + " 42", "v2 levelpages 3 preview " + "a"*32 + " 42"),
            ("levelpages 3 watch " + "a"*32 + " -1 0 notify", "v2 levelpages 3 watch " + "a"*32 + " -1 0 notify"),
            ("gpu 3", "v2 gpu 3"),
            ("rayscene 3", "v2 rayscene 3"),
            ("rayscene 3 inspect", "v2 rayscene 3 inspect"),
            ("rayscene 3 inspect layers auto 20", "v2 rayscene 3 inspect layers auto 20"),
            ("rayscene 3 inspect base 4 25 12", "v2 rayscene 3 inspect base 4 25 12"),
            ("rayscene 3 stats", "v2 rayscene 3 stats"),
            ("rayscene 3 ground", "v2 rayscene 3 ground"),
            ("rayscene 3 rebuild-ground", "v2 rayscene 3 rebuild-ground"),
            ("rayscene 3 rebuild-crowns", "v2 rayscene 3 rebuild-crowns"),
            ("rayscene 3 graph", "v2 rayscene 3 graph"),
            ("rayscene 3 rebuild", "v2 rayscene 3 rebuild"),
            ("rayscene 3 save", "v2 rayscene 3 save"),
            ("rayscene 3 load", "v2 rayscene 3 load"),
            ("rayscene 3 close", "v2 rayscene 3 close"),
            ("pacing 3", "v2 pacing 3"),
            ("pacing 3 mailbox 90", "v2 pacing 3 mailbox 90"),
            ("pacing 3 fifo 0", "v2 pacing 3 fifo 0"),
            ("map 3", "v2 map 3"),
            ("layout 3 light", "v2 layout 3 light"),
            ("preview 3", "v2 preview 3"),
            ("preview 3 shadows", "v2 preview 3 shadows"),
            ("preview 3 shadows feedback 64", "v2 preview 3 shadows feedback 64.0"),
            ("preview 3 overlay 0", "v2 preview 3 overlay 0"),
            ("preview 3 matcap silver -90 2", "v2 preview 3 matcap silver -90.0 2.0"),
            ("preview 3 quality .5 1", "v2 preview 3 quality 0.5 1"),
            ("view 3 matcap", "v2 view 3 matcap"),
            ("scatter 3 -415 -8801", "v2 scatter 3 -415.0 -8801.0"),
            ("graph 3", "v2 graph 3 0"),
            ("graph 3 --move 1 2 -8 12.5", "v2 graph 3 move 1 2 -8.0 12.5"),
            ("graph 3 --bundle 1 2 forest_2", "v2 graph 3 bundle 1 2 forest_2"),
            ("graph 3 --cursor 7", "v2 graph 3 7"),
            ("prototype 3 1 4", "v2 prototype 3 1 4"),
            ("prototype 3 1 4 add", "v2 prototype 3 1 4 add"),
            ("prototype 3 1 4 2", "v2 prototype 3 1 4 2"),
            ("prototype 3 1 4 2 remove", "v2 prototype 3 1 4 2 remove"),
            ("prototype 3 1 4 2 0.25 1.2", "v2 prototype 3 1 4 2 0.25 1.2"),
            ("source 3 1 14", "v2 source 3 1 14"),
            ("source 3 1 14 scene", "v2 source 3 1 14 scene"),
            ("source 3 1 14 analytic", "v2 source 3 1 14 analytic"),
            ("source 3 1 14 group 0", "v2 source 3 1 14 group 0"),
            ("knob 3 1 2", "v2 knob 3 1 2"),
            ("knob 3 1 2 value", "v2 knob 3 1 2 value"),
            ("knob 3 1 2 value .49", "v2 knob 3 1 2 value 0.49"),
            ("knob 3 1 1 origin 5 0 -12", "v2 knob 3 1 1 origin 5.0 0.0 -12.0"),
            ("wire 3 1 4 density", "v2 wire 3 1 4 density"),
            ("wire 3 1 4 density clear", "v2 wire 3 1 4 density clear"),
            ("wire 3 1 4 density 2 out", "v2 wire 3 1 4 density 2 out"),
            ("pin 3", "v2 pin 3"),
            ("pin 3 clear", "v2 pin 3 clear"),
            ("pin 3 map -415 -8801 4", "v2 pin 3 map -415.0 -8801.0 4.0"),
            ("pin 3 pick .2 .3", "v2 pin 3 pick 0.2 0.3"),
            ("pin 3 id " + "2b"*16, "v2 pin 3 id " + "2b"*16),
            ("pin 3 value 0", "v2 pin 3 value 0"),
            ("nearby 3 -415 -8801 4.5", "v2 nearby 3 -415.0 -8801.0 4.5"),
            ("canopy 3 --stand -415 -8801", "v2 canopy 3 stand -415.0 -8801.0"),
            ("canopy 3 -415 -8801", "v2 canopy 3 -415.0 -8801.0"),
            ("terrain 3 -415 -8801", "v2 terrain 3 -415.0 -8801.0"),
            ("ecotope 3 4", "v2 ecotope 3 4"),
            ("ray 3 .5 .5", "v2 ray 3 0.5 0.5"),
            ("project 3 -415 980.5 -8801", "v2 project 3 -415.0 980.5 -8801.0"),
            ("trace 3 1 2 3 0 -1 0", "v2 trace 3 1.0 2.0 3.0 0.0 -1.0 0.0"),
            ("selection 3", "v2 selection 3 0"),
            ("selection 3 --cursor 12", "v2 selection 3 12"),
            ("box 3 0 0 1 1", "v2 box 3 0 0.0 0.0 1.0 1.0"),
            ("box 3 0 0 1 1 --cursor 12", "v2 box 3 12 0.0 0.0 1.0 1.0"),
            ("marquee 3 replace .1 .2 .3 .4", "v2 marquee 3 replace 0.1 0.2 0.3 0.4"),
            ("marquee 3 add 0 0 1 1", "v2 marquee 3 add 0.0 0.0 1.0 1.0"),
            ("region 3 0 0 1 1", "v2 region 3 0.0 0.0 1.0 1.0"),
            ("markers 3 0 0 1 1", "v2 markers 3 0.0 0.0 1.0 1.0"),
            ("pixels 3 0 0 1 1", "v2 pixels 3 0.0 0.0 1.0 1.0"),
            (["asset", "3", "Moss \u00e9%"], "v2 asset 3 0 text Moss%20%C3%A9%25"),
            ("asset 3 %20", "v2 asset 3 0 %20"),
            ("resolve 3 " + "a"*32, "v2 resolve 3 " + "a"*32),
            ("asset 3 tree --cursor 4", "v2 asset 3 4 tree"),
        ):
            with self.subTest(command=command):
                self.invoke(command, wire)

    def test_invalid_snap(self):
        for args in ("0 --embed 101", "--embed nan", "-4097", "inf", "0 --embed -1"):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "snap", "3", "base", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_invalid_graph_move(self):
        for args in ("0 2 0 1", "3 0 0 1", "3 2 -inf 0", "1 2 0 1000001",
                     "4 3 x 0", "1 2 3 4 --cursor 7"):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "graph", "3", "--move", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_invalid_channel_operations(self):
        for args in ("op", "op mix set", "op ecotope bad/key", "ops density 4294967296",
                     "ops ecotope -1", "ops density 0 1", "op coverage " + "x" * 65):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "brush", "3", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_invalid_channel_filters(self):
        for args in ("test 2", "test 3 2 4", "test inf 0", "filters 1", "slope 91", "slope -1", "slope nan", "slope 5 2",
                     "elevation", "elevation off 10", "elevation nan 5", "elevation 30 20"):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "brush", "3", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_invalid_prototype(self):
        for args in ("0 3", "2 -1", "1 4 8", "1 4 add 3", "1 4 0 1", "1 4 1 10 -1",
                     "1 4 1 101 2", "1 4 1 nan 1", "1 4 1 2 bad", "1 4 1 remove 1 2"):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "prototype", "3", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_invalid_source(self):
        for args in ("0 3", "2 -1", "1 4 hill", "1 4 group", "1 4 group -1",
                     "1 4 group 2147483647", "1 4 scene 1", "1 4 analytic 1"):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "source", "3", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_invalid_knob(self):
        for args in ("0 3", "2 -1", "1 4 bad-key", "1 2 a nan", "1 2 a 0 1 2 3",
                     "1 4 a inf", "1 4 a bad", "1 3 " + "x"*25):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "knob", "3", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_invalid_wire(self):
        for args in ("0 3 a", "2 -1 a", "1 4 no-name", "1 2 a clear extra", "1 2 a 0 out",
                     "1 4 a 3", "2 4 a x y", "1 3 a 4 #", "1 3 a 4 out ignored"):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "wire", "3", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_invalid_pin(self):
        for args in ("pick 1 0", "pick nan 0", "pick .5", "map 1 2 0", "map 0 1 bad",
                     "map 1 2 inf", "clear 0", "value -1", "value 4294967295",
                     "id " + "g"*32, "id abc"):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "pin", "3", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_invalid_rows(self):
        for args in ("rows 0 1", "rows 0 -1 .25", "rows hi", "rows 0 1 nan",
                     "rows -1", "rows 0 1 1.01", "layer density 0 1",
                     "tip 0", "preset", "preset " + "a"*128, "presets -1", "presets 1 2",
                     "reset_tip 1", "orientation 2 0", "orientation 1 nan", "orientation 1 181",
                     "focus 1", "depth 3", "depth .001 0", "depth 30 5000", "invert 0.5",
                     "pressure 0", "pressure 1 .5", "profile unknown", "alpha path",
                     "inputs 1", "history 1", "pick 0", "pick nan 2", "targets 1 1.1", "targets 0 1 0",
                     "weights 0 0 0", "weights .2 -1 .2", "weights 1 1", "weights .1 nan 0"):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "brush", "3", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_gpu_pass_cli(self):
        with patch.object(editor_tcp, "Client") as start, \
                patch.object(sys, "argv", ["editor_tcp.py", "1234", "gpu", "3", "--passes"]), \
                patch.dict(os.environ, TOURMALINE_EDITOR_TCP_TOKEN="c" * 64), \
                contextlib.redirect_stdout(io.StringIO()) as output:
            client = start.return_value.__enter__.return_value
            client.request.side_effect = [
                "v2 ok scene=3 frame=10 read_at=12 view=lit profile=full scale=1 ms=2 passes=1",
                "v2 ok scene=3 frame=10 index=0 name=Main ms=1.5 truncated=0"]
            self.assertEqual(editor_tcp.main(), 0)
            client.authenticate.assert_called_once_with("c" * 64)
            self.assertEqual(json.loads(output.getvalue())["passes"][0]["name"], "Main")
            self.assertNotIn("c" * 64, output.getvalue())

    def test_gpu_snapshot(self):
        client = Mock()
        header = "v2 ok scene=7 frame=51 read_at=54 view=matcap profile=editing scale=0.75 ms=3 passes=2"
        rows = [f"v2 ok scene=7 frame=51 index={i} name=Main%20{label} ms=1.5 truncated=0"
                for i, label in enumerate(("A", "B"))]
        client.request.side_effect = [header, *rows]
        result = editor_tcp.inspect_gpu(client, 7)
        self.assertEqual(result["frame"], 51)
        self.assertEqual(result["passes"][1]["name"], "Main B")
        client.request.assert_any_call("v2 gpu 7 51 1")
        for bad in ("v2 error stale_frame", rows[0], rows[1].replace("51", "52"),
                    rows[1].replace("1.5", "nan"), rows[1].replace("scene=7", "scene=8")):
            client.request.side_effect = [header, rows[0], bad]
            with self.assertRaises(ValueError):
                editor_tcp.inspect_gpu(client, 7)
        client.request.side_effect = [header.replace("passes=2", "passes=0")]
        self.assertEqual(editor_tcp.inspect_gpu(client, 7)["passes"], [])

    def test_screen_region(self):
        view = "view=unlit viewport=800x600"
        render = "view=unlit profile=editing scale=0.75 terrain=material frame="
        shot = "scope=55 source=mesh view=unlit clip=partial rect=0,0.1,0.5,0.9 frame="
        for moved in (False, True):
            client = Mock()
            last = shot.replace("0.5", "0.6") if moved else shot
            client.request.side_effect = ["v2 ok scene=7 " + v for v in
                (view, render+"1", shot+"2", "view=unlit hits="+",".join(["mesh:55"]*9),
                 render+"4", last+"5", render+"6", view)]
            report = editor_tcp.inspect_screen(client, 7, 55, pixels=True)
            self.assertEqual(report["consistent"], not moved)
            self.assertEqual(report["grid"][1][1], "mesh:55")
            client.request.assert_any_call("v2 region 7 0.0 0.1 0.5 0.9")
            client.request.assert_any_call("v2 pixels 7 0.0 0.1 0.5 0.9")

    def test_screen_empty_rect_skips_readback(self):
        for geometry in ("clip=behind", "clip=inside rect=0.3,0.2,0.3,0.2"):
            client = Mock()
            view = "view=lit"
            render = "view=lit frame=5"
            shot = "scope=selection source=bounds view=lit " + geometry
            client.request.side_effect = ["v2 ok scene=7 " + v for v in
                                          (view, render, shot, shot, render, view)]
            report = editor_tcp.inspect_screen(client, 7, pixels=True)
            self.assertTrue(report["consistent"])
            self.assertNotIn("pixels", report)
            self.assertNotIn("region", report)

    def test_bad_gizmo_controls(self):
        for args in ("space", "space bounds", "mode local", "pivot rotate", "mode scale 2"):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "gizmo", "3", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_bad_footprint(self):
        for args in ("0 nan", "inf 1", "1 2 --pressure 2", "1 2 --pressure nan", "0 1 --type line"):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "footprint", "3", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_bad_preview_controls(self):
        for args in ("shadows feedback", "shadows camera nan", "shadows cascades 1",
                     "quality .8 1", "quality 1 2", "overlay 2", "matcap stone 0 1",
                     "matcap silver 181 1", "matcap clay nan 2", "matcap clay 45 .49"):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "preview", "3", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_long_paths(self):
        self.invoke("paint 3 --path" + " -401.125 -8791.25 .875" * 64,
                    "v2 paint 3 line path" + " -401.125,-8791.25,0.875" * 64)
        with patch("socket.create_connection") as connect:
            sock = connect.return_value
            sock.makefile.return_value.readline.return_value = b"v2 ok changed=4\n"
            with editor_tcp.Client(1234) as client:
                wire = "v2 stroke 3 line path" + " 0.123456,0.234567,1" * 64
                self.assertEqual(client.request(wire), "v2 ok changed=4")
                for bad in (wire + "\n", "v2 node " + "1" * 128, "v2 paint " + "1" * 4096):
                    with self.assertRaises(ValueError):
                        client.request(bad)
            sock.sendall.assert_called_once_with(wire.encode("ascii") + b"\n")

    def test_bad_paths(self):
        for args in ("0 0 1", "0 0 1 0 0", "0 0 1 .5 .5 -1", "0 0 1 1 0 .1", "0 0 nan 0 0 0",
                     "--type dab .1 0 1 .1 .1 .2", "0 0 0 " * 65,
                     ".00000012345678912345678 .00000012345678912345678 .00000012345678912345678 " * 64):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "stroke", "3", "--path", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_bad_pacing_controls(self):
        for args in ("mailbox", "fast 90", "fifo -1", "relaxed 1001", "immediate NaN", "fifo 0 1"):
            with self.subTest(args=args), patch.object(editor_tcp, "Client") as start, \
                    patch.object(sys, "argv", ["editor_tcp.py", "1234", "pacing", "3", *args.split()]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                editor_tcp.main()
            start.assert_not_called()

    def test_asset_search_limits(self):
        for term in ("", "a" * 65, "\u00e9" * 33, "..\\file", "a/b", "abc\n"):
            with self.assertRaises(ValueError):
                editor_tcp.asset_search(1, 0, term)
        self.assertEqual(editor_tcp.asset_search(4, 6, "a b"), "v2 asset 4 6 text a%20b")

    def test_replay_profile_separates_commands_and_captures(self):
        from editor_tcp_replay import profile_summary
        rows = []
        for i in range(20):
            rows.append(f"[BrushFrame] frame={i} cpu={i+1} tool=sculpt action=drag "
                        f"capture={15 if i == 19 else 0} png={12 if i == 19 else 0} "
                        f"pixels=0 recreate=0 demand=0 live=1 cmd={'paint' if i == 2 else 'none'} tcp=0.25")
        lines = list(profile_summary("log header\n" + "\n".join(rows)))
        self.assertIn("CPU all n=20 median=10.500 p95=19.000 max=20.000 ms frame=19", lines)
        self.assertIn("CPU tcp/paint n=1 median=0.250 p95=0.250 max=0.250 ms frame=2", lines)
        self.assertTrue(any("pointer/sculpt/drag n=19" in line for line in lines))
        self.assertTrue(any("png n=1 median=12.000" in line for line in lines))
        self.assertTrue(any("capture n=1 median=15.000" in line for line in lines))
        with self.assertRaises(ValueError):
            list(profile_summary("no timing"))

    def test_asset_workspace(self):
        for command in ("orient 1 scene ortho", "orient 1 prefab left", "orient 1 particles iso",
                        "clip 1 add sound step", "clip 1 set 0 effect dust", "clip 1 remove 0",
                        "clip 1 save", "clip 1 discard", "clip 1 reload", "clip 1 prefab 1", "clip 1 joint 8", "openprefab 1 "+"a"*32, "clip 1", "clip 1 play", "clip 1 cue 0", "clip 1 seek 1.5",
                        "machine 1 state run", "machine 1 param speed float", "clip 1 follow 0",
                        "machine 1 connect idle run speed > 1.25", "machine 1 connect * idle reset",
                        "machine 1 move run -12 30", "machine 1 transition 0", "machine 1 priority 1 0", "machine 1 reset", "machine 1 tick", "machine 1 set run 1",
                        "machine 1 take " + "a" * 32 + " 1", "machine 1 bind jump " + "a" * 32 + " 0 once 1", "workspace 1", "workspace 1 animation", "workspace 1 world",
                        "workspace 1 graph", "openasset 1 " + "a" * 32):
            self.invoke(command, "v2 " + command)

    def test_mixed_drag_profile(self):
        from editor_tcp_replay import profile_summary

        def trace(commands):
            return "\n".join(
                f"[BrushFrame] frame={i} cpu={i+1} tool=idle action=idle capture=0 png=0 "
                f"pixels=0 recreate=0 demand=0 live=0 cmd={cmd} tcp={i/10} masks={i/100}"
                for i, cmd in enumerate(commands.split()))

        # One unmarked paint, then one immediate paint and one queued behind idle frames.
        text = trace("paint render paint brush render none none paint none undo")
        lines = list(profile_summary(text, [2, 5]))
        self.assertIn("CPU mixed/frame n=2 median=5.500 p95=8.000 max=8.000 ms frame=7", lines)
        self.assertIn("CPU mixed/handler n=2 median=0.450 p95=0.700 max=0.700 ms frame=7", lines)
        self.assertIn("CPU mixed/next_frame n=2 median=6.500 p95=9.000 max=9.000 ms frame=8", lines)
        self.assertIn("CPU mixed/masks n=2 median=0.055 p95=0.080 max=0.080 ms frame=8", lines)
        for commands in ("none paint brush", "render undo paint brush", "render", "render paint"):
            with self.subTest(commands=commands), self.assertRaises(ValueError):
                list(profile_summary(trace(commands), [1]))

    def test_inspect_mesh_and_moving_target(self):
        guid = "a" * 32
        view = "view=lit viewport=200x100"
        render = "view=lit profile=full scale=1 terrain=material frame="
        hit = "hit=mesh:13 point=4,5,6 distance=1"
        for end in (hit, "hit=miss"):
            client = Mock()
            client.request.side_effect = [
                "v2 ok scene=8 " + row for row in (
                    view, render+"1", hit, "view=lit hits=" + ",".join(["mesh:13"] * 9),
                    f"node=13 guid={guid} name=Forest%20Tree",
                    f"guid={guid} kind=model name=Tree%20A", end, render+"10", view)]
            result = editor_tcp.inspect_view(client, 8, 0, .99, .1, scatter=True, brush="dab")
            self.assertNotIn("brush", result)
            self.assertNotIn("scatter", result)
            self.assertEqual(result["consistent"], hit == end)
            self.assertEqual(result["rect"], (0, .94, .05, 1))
            self.assertEqual(result["node"]["name"], "Forest Tree")
            self.assertEqual(result["reference_asset"]["name"], "Tree A")
            self.assertEqual(len(result["grid"]), 3)
            self.assertNotIn("pixels", result)
            self.assertEqual(client.request.call_args_list[5].args, ("v2 resolve 8 " + guid,))
            verbs = [call.args[0].split()[1] for call in client.request.call_args_list]
            self.assertEqual(set(verbs), {"view", "render", "region", "ray", "node", "resolve"})

    def test_inspect_texture_changes_and_repeated_hits(self):
        view = "view=lit viewport=200x100"
        render = "view=lit profile=full scale=1 terrain=material frame="
        hit = "hit=mesh:9 point=4,5,6 distance=1"
        for final in ("3/0/11", "1/0/11"):
            client = Mock()
            client.request.side_effect = [
                "v2 ok scene=8 " + row for row in (
                    view, render+"1", hit,
                    "view=lit hits=mesh:9,mesh:9,bounds:3,mesh:9,miss,miss,miss,miss,mesh:9",
                    "node=9 guid=none", "frame=3 node=9 material=14 base=3/0/11",
                    "node=3 guid=none", "frame=4 node=3 material=none base=none",
                    f"frame=5 node=9 material=14 base={final}",
                    "frame=6 node=3 material=none base=none", hit, render+"8", view)]
            report = editor_tcp.inspect_view(client, 8, .5, .5, textures=True, neighbors=True)
            self.assertEqual(report["consistent"], final == "3/0/11")
            self.assertEqual(report["textures"]["9"]["base"], "3/0/11")
            self.assertEqual(report["textures"]["3"]["material"], "none")
            calls = [c.args[0] for c in client.request.call_args_list if " textures " in c.args[0]]
            self.assertEqual(calls, ["v2 textures 8 9", "v2 textures 8 3"] * 2)

    def test_inspect_painted_terrain_and_shared_references(self):
        client = Mock()
        view = "view=matcap viewport=800x600"
        render = "view=matcap profile=editing scale=0.75 terrain=matcap frame="
        hit = "hit=terrain point=4,5,6 distance=1"
        guid = "b" * 32
        client.request.side_effect = [
            "v2 ok scene=8 " + row for row in (
                view, render+"1", hit,
                "view=matcap hits=mesh:9,bounds:3,mesh:9,miss,terrain,mesh:9,terrain,miss,miss",
                "mix=4:25,5:75 rows=7", "index=4 name=Copper%20foothills", "index=5 name=Cedar",
                f"node=9 guid={guid}", f"guid={guid} kind=mesh name=Island",
                f"node=3 guid={guid}", "mix=4:25,5:75 rows=7", hit, render+"15", view)]
        report = editor_tcp.inspect_view(client, 8, .5, .5, neighbors=True)
        self.assertTrue(report["consistent"])
        self.assertEqual(report["base_weight"], 155)
        self.assertEqual(report["ecotopes"][0]["name"], "Copper foothills")
        self.assertEqual(list(report["neighbors"]), ["mesh:9", "bounds:3"])
        self.assertEqual(list(report["references"]), [guid])
        client.request.assert_any_call("v2 terrain 8 4.0 6.0")

    def test_inspect_brush_checks_terrain_settings_and_forecast(self):
        view = "view=matcap viewport=800x600"
        render = "view=matcap profile=editing scale=0.75 terrain=matcap frame="
        hit = "hit=terrain point=4,5,6 distance=1"
        surface = "mix=none rows=7 rgba=98,3,73,255"
        brush = ["tool=channels op=paint", "tool=channels layer=mix", "predicted=40 tiles=1",
                 "weights=1,1,1", "height=0", "height_blocked=0", "key=underpaint",
                 "key=add", "key=multiply"]
        for i in range(-1, len(brush) + 1):
            end = [*brush, surface]
            if i >= 0:
                end[i] += "2"
            client = Mock()
            client.request.side_effect = [
                "v2 ok scene=8 " + row for row in (
                    view, render+"1", hit, "view=matcap hits=" + ",".join(["terrain"] * 9),
                    surface, *brush, *end, hit, render+"27", view)]
            report = editor_tcp.inspect_view(client, 8, .5, .5, brush="erase", pressure=.25)
            self.assertEqual(report["consistent"], i == -1)
            self.assertEqual(report["brush"]["operations"]["coverage"], "multiply")
            self.assertEqual(report["brush"]["footprint"]["predicted"], "40")
            client.request.assert_any_call("v2 footprint 8 erase 4.0 6.0 0.25")
            client.request.assert_any_call("v2 brush 8 test 4.0 6.0")
        for op, force in (("bad", 1), ("line", 1), (None, .7), ("smooth", -1),
                          ("dab", float("nan")), ("rake", 1.1)):
            with self.assertRaises(ValueError):
                editor_tcp.inspect_view(client, 8, .5, .5, brush=op, pressure=force)

    def test_inspect_command_brush_arguments(self):
        for suffix, op, pressure in (("--brush", "dab", None), ("--brush rake --pressure 0", "rake", 0.0)):
            argv = ["editor_tcp.py", "1234", "inspect", "8", ".3", ".51", *suffix.split()]
            with patch.object(editor_tcp, "Client") as start, patch.object(sys, "argv", argv), \
                    patch.dict(os.environ, TOURMALINE_EDITOR_TCP_TOKEN="a" * 64), \
                    patch.object(editor_tcp, "inspect_view", return_value={"consistent": True}) as inspect, \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(editor_tcp.main(), 0)
                client = start.return_value.__enter__.return_value
                inspect.assert_called_once_with(client, 8, .3, .51, .05, False, False, False, None, op, pressure, False)

    def test_inspect_terrain_and_sculpt(self):
        view = "view=matcap viewport=800x600"
        render = "view=matcap profile=editing scale=0.75 terrain=matcap frame="
        hit = "hit=terrain point=4,5,6 distance=1"
        surface = "mix=none rows=7 rgba=98,3,73,255"
        for op in (None, "raise"):
            brush = ["tool=sculpt op=raise", "tool=sculpt radius=6", "predicted=8"] if op else []
            client = Mock()
            client.request.side_effect = [
                "v2 ok scene=8 " + row for row in (
                    view, render+"1", hit, "view=matcap hits=" + ",".join(["terrain"] * 9),
                    surface, *brush, *brush, surface.replace("98,3", "98,5"), hit, render+"15", view)]
            report = editor_tcp.inspect_view(client, 8, .5, .5, brush=op)
            self.assertFalse(report["consistent"])
            if op:
                self.assertNotIn("operations", report["brush"])
                client.request.assert_any_call("v2 footprint 8 raise 4.0 6.0 1.0")
            else:
                self.assertNotIn("brush", report)

    def test_inspect_scatter_checks_repeated_sample(self):
        view = "view=unlit viewport=200x100"
        render = "view=unlit profile=editing scale=0.75 terrain=albedo frame="
        hit = "hit=terrain point=-415,980,-8801 distance=1"
        mask = "tile=-4,-69 preview=outside mask=0.625"
        for end in (mask, mask.replace("0.625", "0")):
            client = Mock()
            client.request.side_effect = [
                "v2 ok scene=8 " + row for row in (
                    view, render+"1", hit, "view=unlit hits=" + ",".join(["terrain"] * 9),
                    "mix=none rows=7", mask, end, "mix=none rows=7", hit, render+"10", view)]
            report = editor_tcp.inspect_view(client, 8, .5, .5, scatter=True)
            self.assertEqual(report["consistent"], mask == end)
            self.assertEqual(report["scatter"]["mask"], "0.625")
            self.assertNotIn("accepted", report["scatter"])
            client.request.assert_any_call("v2 scatter 8 -415.0 -8801.0")

    def test_inspect_compares_placement_identity_even_if_count_is_unchanged(self):
        view = "view=unlit viewport=200x100"
        render = "view=unlit profile=editing scale=0.75 terrain=albedo frame="
        hit = "hit=terrain point=-415,980,-8801 distance=1"
        mask = "tile=-4,-69 preview=ready mask=0.625 accepted=37 candidates=4096"
        nearby = "count=3 nearest=5 limited=0 stable=" + "a" * 32
        for end in (nearby, nearby[:-1] + "b"):
            client = Mock()
            client.request.side_effect = [
                "v2 ok scene=8 " + row for row in (
                    view, render+"1", hit, "view=unlit hits=" + ",".join(["terrain"] * 9),
                    "mix=none rows=7", mask, nearby, mask, end, "mix=none rows=7", hit, render+"10", view)]
            report = editor_tcp.inspect_view(client, 8, .5, .5, nearby=4.5)
            self.assertEqual(report["consistent"], nearby == end)
            self.assertEqual(report["nearby"]["stable"], "a" * 32)
            self.assertEqual(report["scatter"]["accepted"], "37")
            client.request.assert_any_call("v2 nearby 8 -415.0 -8801.0 4.5")
        for value in (0, -1, float("inf"), float("nan")):
            with self.assertRaises(ValueError):
                editor_tcp.inspect_view(client, 8, .5, .5, nearby=value)

    def test_no_retry_after_disconnect(self):
        with patch("socket.create_connection") as connect:
            sock = connect.return_value
            sock.makefile.return_value.readline.return_value = b""
            with editor_tcp.Client(1234) as client:
                with self.assertRaises(OSError):
                    client.request("v2 undo 3")
            sock.sendall.assert_called_once_with(b"v2 undo 3\n")


if __name__ == "__main__":
    unittest.main()

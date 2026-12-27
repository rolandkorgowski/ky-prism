import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest
ROOT=Path(__file__).resolve().parents[1]
BUILD=Path(os.environ.get('PRISM_BUILD_DIR') or ROOT/'build') # ./run.sh binarka has its own
def isolated(home,**extra):
 """Environment of a throw-away account. Snap terminals (e.g. Alacritty) export
 XDG_*_HOME as absolute paths into the real home: a new HOME alone would still
 read and write the user's own ky-prism settings."""
 env=dict(os.environ)
 for key in ('XDG_DATA_HOME','XDG_CONFIG_HOME','XDG_CACHE_HOME','XDG_STATE_HOME','HYPRLAND_INSTANCE_SIGNATURE'):env.pop(key,None)
 env['HOME']=str(home);env.update(extra)
 return env
class Packaging(unittest.TestCase):
 def test_install_verify_export_and_backup(self):
  with tempfile.TemporaryDirectory() as tmp:
   home=Path(tmp)/'account with space';home.mkdir();dest=Path(tmp)/'packages'
   env=isolated(home)
   config=home/'.config/hypr/hyprland.lua';config.parent.mkdir(parents=True);config.write_text('-- existing\n')
   mime=home/'.config/mimeapps.list';mime.write_text('[Default Applications]\nimage/jpeg=existing-viewer.desktop;\ntext/plain=editor.desktop;\n[Added Associations]\nimage/jpeg=other.desktop;omarchy-prism.desktop;\n[Removed Associations]\nimage/jpeg=blocked.desktop;omarchy-prism.desktop;ky-prism.desktop;\n')
   def run(*args,good=True):
    p=subprocess.run(['python3','-B',str(ROOT/'package.py'),*args],env=env,capture_output=True,text=True)
    if good:self.assertEqual(p.returncode,0,p.stderr)
    return p
   shell=home/'.config/omarchy/shell.json';shell.parent.mkdir(parents=True,exist_ok=True)
   shell.write_text(json.dumps({'bar':{'layout':{'left':[{'id':'kylen.menu'},{'id':'kylen.files-dolphin'},{'id':'clock'}],'right':[{'id':'sound'}]}}}))
   run('install');run('verify')
   if (BUILD/'nvjpeg-build.json').is_file() and json.loads((BUILD/'nvjpeg-build.json').read_text()).get('enabled'):self.assertTrue((home/'.local/share/omarchy-prism/lib/libprism_nvjpeg.so').is_file())
   layout=json.loads(shell.read_text())['bar']['layout']
   self.assertEqual([r['id'] for r in layout['left']],['kylen.menu','kylen.files-dolphin','kylen.prism','kylen.prism-terminal','kylen.prism-chrome','clock'])
   self.assertEqual(layout['right'],[{'id':'sound'}])
   self.assertTrue(os.access(home/'.local/bin/omarchy-prism-open',os.X_OK))
   import configparser
   parsed=configparser.ConfigParser();parsed.read(mime)
   self.assertEqual(parsed['Default Applications']['image/jpeg'],'ky-prism.desktop;')
   self.assertEqual(parsed['Default Applications']['text/plain'],'editor.desktop;')
   self.assertEqual(parsed['Added Associations']['image/jpeg'],'other.desktop;ky-prism.desktop;')
   desktop=(home/'.local/share/applications/ky-prism.desktop').read_text()
   self.assertIn('Exec="'+str(home/'.local/bin/ky-prism')+'" %f',desktop)
   self.assertEqual((home/'.local/share/omarchy-prism/bin/ky-prism').read_bytes(),(home/'.local/share/omarchy-prism/bin/omarchy-prism').read_bytes())
   self.assertEqual(parsed['Removed Associations']['image/jpeg'],'blocked.desktop;')
   launch_env=dict(env,XDG_DATA_HOME=str(home/'.local/share'),XDG_CACHE_HOME=str(home/'.cache'),QT_QPA_PLATFORM='offscreen',QT_QPA_PLATFORMTHEME='',PRISM_GPU='auto')
   for command in ['ky-prism','omarchy-prism']:
    version=subprocess.run([str(home/'.local/bin'/command),'--version'],env=launch_env,capture_output=True,text=True,timeout=10)
    self.assertEqual(version.returncode,0,version.stderr)
    self.assertEqual(version.stdout.strip(),'ky-prism 0.26.1')
   self.assertIn('Name=ky-prism',desktop)
   self.assertIn('NoDisplay=true',(home/'.local/share/applications/omarchy-prism.desktop').read_text())
   self.assertIn('-- existing',config.read_text());self.assertEqual(config.read_text().count('require("hypr.prism")'),1)
   run('install');self.assertEqual(sum(r['id']=='kylen.prism' for r in json.loads(shell.read_text())['bar']['layout']['left']),1);self.assertEqual(config.read_text().count('require("hypr.prism")'),1)
   favorites=home/'.local/share/omarchy-prism/favorites.json';favorites.write_text('{"version":1,"photos":[]}')
   bookmarks=home/'.local/share/omarchy-prism/bookmarks.json';bookmarks.write_text('["/photos"]')
   language=home/'.local/share/omarchy-prism/language.json';language.write_text('{"version":1,"language":"en","unrelated":"must not be exported"}')
   ctl=subprocess.run(['python3','-B',str(ROOT/'prismctl.py'),'export','--system','--katalog',str(dest)],env=dict(env,PRISM_BACKUP_DIR=str(Path(tmp)/'b')),capture_output=True,text=True,stdin=subprocess.DEVNULL)
   self.assertEqual(ctl.returncode,0,ctl.stderr)
   archive=next(dest.glob('ky-prism-*-przeniesienie.tar.gz'))
   self.assertEqual(hashlib.sha256(archive.read_bytes()).hexdigest(),Path(str(archive)+'.sha256').read_text().split()[0])
   with tarfile.open(archive) as tar:
    top=tar.getnames()[0].split('/')[0]
    manifest=json.load(tar.extractfile(top+'/MANIFEST.json'))
    for name,sha in manifest.items():self.assertEqual(hashlib.sha256(tar.extractfile(top+'/'+name).read()).hexdigest(),sha)
    for required in ['run.sh','prismctl.py','src/document.cpp','src/gtk/window.cpp','src/nvjpeg_backend.cpp','tests/gtk_ui.cpp','terminal-plugin/WarpGlow.frag.qsb']:
     self.assertIn(required,manifest)
    self.assertIn(top+'/INSTALACJA.txt',tar.getnames());self.assertIn(top+'/KOPIA.txt',tar.getnames())
    self.assertNotIn(top+'/prebuilt/ky-prism',tar.getnames())
   # A package unpacked elsewhere installs: settings by import, then install.
   extracted=Path(tmp)/'exported';extracted.mkdir()
   with tarfile.open(archive) as tar:tar.extractall(extracted,filter='data')
   bundle=extracted/top;(bundle/'build').mkdir()
   import shutil
   shutil.copy2(BUILD/'ky-prism',bundle/'build/ky-prism')
   restored=Path(tmp)/'restored';restored.mkdir();restore_env=dict(env,HOME=str(restored),PRISM_BACKUP_DIR=str(Path(tmp)/'b2'));restore_env.pop('PRISM_BUILD_DIR',None)
   for args in [[str(bundle/'prismctl.py'),'import'],[str(bundle/'package.py'),'install'],[str(restored/'.local/share/omarchy-prism/source/package.py'),'check-source']]:
    result=subprocess.run(['python3','-B',*args],env=restore_env,capture_output=True,text=True)
    self.assertEqual(result.returncode,0,result.stderr)
   self.assertEqual((restored/'.local/share/omarchy-prism/bookmarks.json').read_bytes(),bookmarks.read_bytes())
   restored_language=restored/'.local/share/omarchy-prism/language.json'
   self.assertEqual(json.loads(restored_language.read_text()),{'version':1,'language':'en'})
   self.assertEqual(oct(restored_language.stat().st_mode&0o777),'0o600')
   self.assertTrue(os.access(restored/'.local/bin/omarchy-prism-terminal',os.X_OK))
   self.assertEqual((restored/'.local/share/omarchy-prism/favorites.json').read_bytes(),favorites.read_bytes())
   (home/'.local/bin/ky-prism').write_text('corrupt')
   self.assertNotEqual(run('verify',good=False).returncode,0)
 def test_hyprland_empty_messages_and_actual_errors(self):
  for response,success in [('[]',True), ('[""]',True), ('[" ","\\n"]',True), ('["", "invalid window rule"]',False), ('null',False), ('{}',False), ('[false]',False), ('not JSON',False)]:
   with self.subTest(response=response), tempfile.TemporaryDirectory() as tmp:
    home=Path(tmp)/'home';home.mkdir();bin_dir=Path(tmp)/'bin';bin_dir.mkdir()
    config=home/'.config/hypr/hyprland.lua';config.parent.mkdir(parents=True);config.write_text('-- preserve original\n')
    command=bin_dir/'hyprctl'
    command.write_text('#!/usr/bin/env python3\nimport os,sys\nif sys.argv[1:]==["-j","configerrors"]:print(os.environ["PRISM_TEST_RESPONSE"])\n')
    command.chmod(0o755)
    env=isolated(home,PATH=str(bin_dir)+os.pathsep+os.environ['PATH'],HYPRLAND_INSTANCE_SIGNATURE='prism-test',PRISM_TEST_RESPONSE=response)
    result=subprocess.run(['python3','-B',str(ROOT/'package.py'),'install'],env=env,capture_output=True,text=True)
    self.assertEqual(result.returncode==0,success,result.stderr)
    launcher=home/'.local/bin/omarchy-prism'
    self.assertEqual(launcher.exists(),success)
    if success:
     self.assertIn('require("hypr.prism")',config.read_text())
     self.assertTrue(os.access(launcher,os.X_OK))
    else:
     self.assertEqual(config.read_text(),'-- preserve original\n')
     self.assertFalse((home/'.config/hypr/prism.lua').exists())
 def test_layout_preserves_widget_options_and_deduplicates(self):
  spec=importlib.util.spec_from_file_location('prism_package',ROOT/'package.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
  original={'bar':{'layout':{'left':[{'id':'kylen.menu'},{'id':'kylen.files-dolphin'},{'id':'clock'}],'right':[{'id':'sound'},{'id':'kylen.prism','settings':{'animate':False}},{'id':'kylen.prism-terminal','settings':{'custom':True}}]}}}
  result=module.shell_layout(original)
  self.assertEqual([r['id'] for r in result['bar']['layout']['left']],['kylen.menu','kylen.files-dolphin','kylen.prism','kylen.prism-terminal','kylen.prism-chrome','clock'])
  self.assertEqual(result['bar']['layout']['left'][2]['settings'],{'animate':False})
  self.assertEqual(result['bar']['layout']['left'][3]['settings'],{'custom':True})
  self.assertEqual(result['bar']['layout']['right'],[{'id':'sound'}])
  self.assertEqual(module.shell_layout(result),result)
  self.assertEqual(len(original['bar']['layout']['right']),3)
 def test_launcher_group_places_terminal_fourth_without_losing_media(self):
  spec=importlib.util.spec_from_file_location('prism_layout_group',ROOT/'package.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
  original={'bar':{'layout':{'left':[{'id':'kylen.menu'},{'id':'kylen.media-glass','custom':True},{'id':'kylen.files-dolphin','animate':False},{'id':'kylen.tidal-hires'}],'center':[],'right':[]}}}
  result=module.shell_layout(original)
  left=result['bar']['layout']['left']
  self.assertEqual([r['id'] for r in left[:5]],['kylen.menu','kylen.files-dolphin','kylen.prism','kylen.prism-terminal','kylen.prism-chrome'])
  self.assertEqual(left[1]['animate'],False)
  self.assertEqual(left[5:],original['bar']['layout']['left'][1:2]+original['bar']['layout']['left'][3:])
  self.assertEqual(module.shell_layout(result),result)
 def test_migration_scope(self):
  project=ROOT.parent
  if not (project/"migration/exporter-reviewed.py").is_file():self.skipTest("Standalone bundle: root migration engine tested in parent project")
  spec=importlib.util.spec_from_file_location('exporter',project/'migration/exporter-reviewed.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
  self.assertIn('.local/share/omarchy-prism',module.USER_ROOTS)
  with tempfile.TemporaryDirectory() as tmp:
   home=Path(tmp);(home/'.local/bin').mkdir(parents=True);(home/'.local/bin/omarchy-prism').write_text('launcher');(home/'.local/bin/ky-prism').write_text('launcher')
   self.assertIn('.local/bin/omarchy-prism',module.user_executable_roots(home))
   self.assertIn('.local/bin/ky-prism',module.user_executable_roots(home))

 def test_media_group_follows_workspaces_and_preserves_options(self):
  spec=importlib.util.spec_from_file_location('prism_media_layout',ROOT/'package.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
  original={'bar':{'layout':{'left':[{'id':'kylen.menu'},{'id':'kylen.media-glass','custom':42},{'id':'kylen.cava-spectrum'},{'id':'omarchy.workspaces'}],'center':[{'id':'omarchy.clock'}],'right':[{'id':'sound'}]}}}
  result=module.shell_layout(original)
  ids=[row['id'] for row in result['bar']['layout']['left']]
  self.assertEqual(ids[-3:],['omarchy.workspaces','kylen.media-glass','kylen.cava-spectrum'])
  self.assertEqual(result['bar']['layout']['left'][-2]['custom'],42)
  self.assertEqual(result['bar']['layout']['center'],original['bar']['layout']['center'])
  self.assertEqual(module.shell_layout(result),result)

class NewIntegration(unittest.TestCase):
 def test_dependency_plans(self):
  from unittest.mock import patch
  spec=importlib.util.spec_from_file_location('prism_deps',ROOT/'dependencies.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
  for distro,expected in [('arch','pacman'),('ubuntu','apt-get'),('debian','apt-get'),('fedora','dnf')]:
   with self.subTest(distro=distro),patch.object(module.platform,'system',return_value='Linux'),patch.object(module.Path,'read_text',return_value='ID='+distro+'\n'):
    command=module.plan();self.assertEqual(command[0],expected)
    self.assertIn('udisks2',command)
    self.assertFalse(any('curl' in item or 'upgrade' in item for item in command))
  # The one-line root commands in the guides list every package the
  # installer would fetch, so ./run.sh install then needs no privileges.
  spec2=importlib.util.spec_from_file_location('prism_ctl_text',ROOT/'prismctl.py');ctl=importlib.util.module_from_spec(spec2);spec2.loader.exec_module(ctl)
  guides={'README.md':(ROOT/'README.md').read_text(),'docs/INSTALACJA.md':(ROOT/'docs/INSTALACJA.md').read_text(),'INSTALACJA.txt':ctl.install_text('x.tar.gz','x',False)}
  for kind,command in [('freebsd','pkg install -y git '),('openbsd','pkg_add git ')]:
   expected_line=command+' '.join(module.plan(kind)[2 if kind=='freebsd' else 1:])
   for name,text in guides.items():
    with self.subTest(guide=name,system=kind):self.assertIn(expected_line,text)
   self.assertNotIn("> /etc/doas.conf\n",'\n'.join(guides.values()).replace('>> /etc/doas.conf',''))
  # Enterprise Linux 10 has its own list (CRB, EPEL, Remi-safe), not Fedora's.
  for release in ['ID="rhel"\nID_LIKE="centos fedora"\nVERSION_ID="10.1"\n','ID="almalinux"\nID_LIKE="rhel centos fedora"\n',
                  'ID="rocky"\nID_LIKE="rhel centos fedora"\n','ID="centos"\nID_LIKE="rhel fedora"\n']:
   with self.subTest(release=release),patch.object(module.platform,'system',return_value='Linux'),patch.object(module.Path,'read_text',return_value=release):
    self.assertEqual(module.family(),'rhel')
    command=module.plan();self.assertEqual(command[0],'dnf');self.assertIn('vips-devel',command)
  with patch.object(module.platform,'system',return_value='Linux'),patch.object(module.Path,'read_text',return_value='ID=fedora\n'):
   self.assertEqual(module.family(),'fedora')
  for system,expected in [('FreeBSD','pkg'),('OpenBSD','pkg_add')]:
   with self.subTest(system=system),patch.object(module.platform,'system',return_value=system):
    command=module.plan();self.assertEqual(command[0],expected)
    self.assertNotIn('udisks2',command)
    self.assertNotIn('lsblk',module.tools(module.family()))
 def test_install_without_root_never_elevates(self):
  from unittest.mock import patch
  import io,contextlib
  spec=importlib.util.spec_from_file_location('prism_deps_noroot',ROOT/'dependencies.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
  out=io.StringIO()
  with patch.object(module,'family',return_value='openbsd'),patch.object(module,'missing',return_value=['gtk4']),\
       patch.object(module.os,'geteuid',return_value=1000),patch.object(module.subprocess,'run') as run,\
       patch.object(sys,'argv',['dependencies.py','install','--bez-roota']),contextlib.redirect_stdout(out):
   with self.assertRaises(SystemExit) as stop:module.main()
  self.assertEqual(stop.exception.code,3)
  run.assert_not_called()
  self.assertIn("pkg_add",out.getvalue());self.assertNotIn('doas pkg_add',out.getvalue())
  self.assertIn('Opcjonalnie, do podglądu filmów: pkg_add ffmpeg',out.getvalue())
  self.assertIn('Opcjonalnie, do zdjęć z serwerów SSH: pkg_add sshfs-fuse',out.getvalue())
 def test_ssh_packages_are_offered_once_and_never_fail_the_install(self):
  from unittest.mock import patch
  import io,contextlib
  spec=importlib.util.spec_from_file_location('prism_deps_remote',ROOT/'dependencies.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
  self.assertEqual(set(module.REMOTE_PACKAGES),set(module.PACKAGES))
  for kind,names in module.REMOTE_PACKAGES.items():
   # A name one system lacks must not stop the required or the video packages.
   self.assertFalse(set(names)&{*module.PACKAGES[kind],*module.VIDEO_PACKAGES[kind]})
  command=['apt-get','install','--no-install-recommends','sshfs']
  def install(answers,missing,tty=True,code=0,elevate=None,home=None):
   calls,out=[],io.StringIO()
   def fake_run(argv,**kwargs):calls.append(argv);return subprocess.CompletedProcess(argv,code)
   with patch.object(module,'family',return_value='debian'),patch.object(module,'extras',return_value=[]),patch.object(module,'missing',return_value=[]),\
        patch.object(module,'video_missing',return_value=[]),patch.object(module,'remote_missing',side_effect=missing),\
        patch.object(module,'remote_plan',return_value=command),patch.object(module.os,'geteuid',return_value=1000),\
        patch.object(module,'privilege',side_effect=elevate,return_value=['sudo']),patch.object(module.sys.stdin,'isatty',return_value=tty),\
        patch.object(module,'input',create=True,side_effect=answers),patch.object(module.subprocess,'run',side_effect=fake_run),\
        patch.dict(os.environ,{'XDG_STATE_HOME':str(home)}),patch.object(sys,'argv',['dependencies.py','install']),\
        contextlib.redirect_stdout(out):
    module.main()  # never an exception, never an exit code
   return calls,out.getvalue()
  with tempfile.TemporaryDirectory() as tmp:
   home=Path(tmp);refusal=home/'ky-prism/bez-serwerow-ssh'
   self.assertEqual(install([],[[]],home=home)[0],[])
   calls,text=install([''],[['sshfs'],[]],home=home)
   self.assertEqual(calls,[['sudo',*command]]);self.assertIn('gotowe',text)
   for code,elevate in [(1,None),(0,RuntimeError('Brak sudo/doas'))]:
    calls,text=install(['t'],[['sshfs'],['sshfs']],code=code,elevate=elevate,home=home)
    self.assertIn('Uwaga: ',text)
   self.assertEqual(install([EOFError()],[['sshfs']],home=home)[0],[])
   calls,text=install([],[['sshfs']],tty=False,home=home)  # nobody to ask
   self.assertEqual(calls,[]);self.assertIn('sudo apt-get install',text)
   self.assertFalse(refusal.exists())
   self.assertEqual(install(['n'],[['sshfs']],home=home)[0],[]);self.assertTrue(refusal.is_file())
   calls,text=install([],[['sshfs']],home=home)  # not asked again
   self.assertEqual(calls,[]);self.assertIn('funkcja opcjonalna',text)
 def test_video_packages_never_fail_the_install(self):
  from unittest.mock import patch
  import io,contextlib
  spec=importlib.util.spec_from_file_location('prism_deps_video',ROOT/'dependencies.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
  calls=[]
  def fake_run(command,**kwargs):
   calls.append(command);return subprocess.CompletedProcess(command,1 if 'ffmpeg' in command else 0)
  video=['apt-get','install','--no-install-recommends','ffmpeg']
  for action,expected in [('check',None),('install',None)]:
   calls.clear();out=io.StringIO()
   with patch.object(module,'family',return_value='debian'),patch.object(module,'extras',return_value=[]),patch.object(module,'missing',return_value=[]),\
        patch.object(module,'remote_missing',return_value=[]),patch.object(module,'video_missing',return_value=['ffmpeg']),patch.object(module,'video_plan',return_value=video),\
        patch.object(module,'privilege',return_value=['sudo']),patch.object(module.os,'geteuid',return_value=1000),\
        patch.object(module.subprocess,'run',side_effect=fake_run),patch.object(sys,'argv',['dependencies.py',action]),\
        contextlib.redirect_stdout(out):
    module.main()  # no SystemExit: photos are complete, videos are optional
   with self.subTest(action=action):
    self.assertIn('Podgląd filmów (opcjonalny',out.getvalue())
    if action=='check':self.assertEqual(calls,[])
    else:
     self.assertIn(['sudo',*module.unattended(video)],calls)
     self.assertIn('Uwaga: pakietów do filmów nie udało się zainstalować',out.getvalue())
 def test_enterprise_linux_repositories_need_consent(self):
  from unittest.mock import patch
  import io,contextlib
  spec=importlib.util.spec_from_file_location('prism_deps_rhel',ROOT/'dependencies.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
  out=io.StringIO()
  with patch.object(module,'family',return_value='rhel'),patch.object(module,'missing',return_value=['vips-cpp']),\
       patch.object(module,'rhel_repos_missing',return_value=['EPEL','Remi-safe']),patch.object(module,'rhel_major',return_value='10'),\
       patch.object(module,'os_release',return_value={'ID':'rhel','VERSION_ID':'10.1'}),\
       patch.object(module,'remote_missing',return_value=[]),patch.object(module,'video_missing',return_value=[]),patch.object(module,'privilege',return_value=['sudo']),\
       patch.object(module,'extras',return_value=[]),patch.object(module,'setup_rhel') as setup,patch.object(module.subprocess,'run') as run,\
       patch.object(module.os,'geteuid',return_value=1000),patch.object(sys,'argv',['dependencies.py','install']),\
       contextlib.redirect_stdout(out):
   with self.assertRaises(RuntimeError) as stop:module.main()
  self.assertIn('--repozytoria',str(stop.exception))
  setup.assert_not_called();run.assert_not_called()
  self.assertIn('remi-release-10.rpm',out.getvalue());self.assertIn('codeready-builder-for-rhel-10',out.getvalue())
 def test_owners_of_libraries(self):
  spec=importlib.util.spec_from_file_location('dependencies_owners',ROOT/'dependencies.py');d=importlib.util.module_from_spec(spec);spec.loader.exec_module(d)
  answers={'debian':('libvips42t64:amd64: /usr/lib/libvips.so.42.20\n','libvips42t64'),
           'arch':('libvips\n','libvips'),'fedora':('vips-libs\n','vips-libs'),'rhel':('vips-libs\n','vips-libs'),
           'freebsd':('vips-8.19.0_2\n','vips'),
           'openbsd':('/usr/local/lib/libgtk-4.so.1.0: gtk+4-4.18.6p0\ngtk+4-4.18.6p0  toolkit\n','gtk+4')}
  for kind,(text,expected) in answers.items():
   d._query=lambda command,text=text:subprocess.CompletedProcess(command,0,text,'')
   self.assertEqual(d.owners(kind,['/usr/lib/libvips.so.42','/usr/lib/libvips-cpp.so.42']),[expected],kind)
  # A file of no package (the base system of the BSDs) is not an error.
  d._query=lambda command:subprocess.CompletedProcess(command,1,'','no package')
  self.assertEqual(d.owners('freebsd',['/lib/libc.so.7']),[])
  self.assertEqual(set(d.RUNTIME_PACKAGES),set(d.PACKAGES))

 def test_the_environment_never_shows_in_a_log(self):
  spec=importlib.util.spec_from_file_location('dependencies_quiet',ROOT/'dependencies.py');d=importlib.util.module_from_spec(spec);spec.loader.exec_module(d)
  secret=d.Environment({'TOKEN':'private'},LC_ALL='C')
  self.assertEqual(secret['TOKEN'],'private');self.assertNotIn('private',repr(secret)+str([secret]))

 def test_drivers_for_films_follow_the_graphics(self):
  spec=importlib.util.spec_from_file_location('dependencies_graphics',ROOT/'dependencies.py');d=importlib.util.module_from_spec(spec);spec.loader.exec_module(d)
  d.installed=lambda kind,names:set();d.available=lambda kind,names,cached=False:list(names)
  for makers,kind,expected in (({'AMD'},'debian',['mesa-va-drivers']),({'Intel'},'debian',['intel-media-va-driver','i965-va-driver']),
                               ({'AMD','Intel','NVIDIA'},'arch',['mesa','intel-media-driver','libva-intel-driver'])):
   d.graphics=lambda makers=makers:makers
   self.assertEqual(d.graphics_plan(kind)[-len(expected):],expected)
  d.graphics=lambda:{'NVIDIA'};self.assertIsNone(d.graphics_plan('debian'));self.assertIsNone(d.graphics_plan('freebsd'))
  d.graphics=lambda:{'AMD'};d.installed=lambda kind,names:set(names);self.assertIsNone(d.graphics_plan('debian'))
  self.assertEqual(d.extras('debian'),[])

 def test_heif_package_of_fedora_is_named(self):
  spec=importlib.util.spec_from_file_location('dependencies_photo',ROOT/'dependencies.py');d=importlib.util.module_from_spec(spec);spec.loader.exec_module(d)
  d.installed=lambda kind,names:set();d.available=lambda kind,names,cached=False:list(names)
  self.assertEqual(d.photo_plan('fedora')[-1],'vips-heif')
  self.assertIsNone(d.photo_plan('arch'));self.assertEqual(d.photo_plan('debian')[-1],'libheif-plugin-dav1d')
  d.installed=lambda kind,names:set(names);self.assertIsNone(d.photo_plan('fedora'))
  d.installed=lambda kind,names:set();d.available=lambda kind,names,cached=False:[];self.assertIsNone(d.photo_plan('rhel'))

 def test_unattended_flags(self):
  spec=importlib.util.spec_from_file_location('prism_deps_flags',ROOT/'dependencies.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
  from unittest.mock import patch
  with patch.object(module.sys.stdin,'isatty',return_value=False):
   self.assertEqual(module.unattended(['dnf','install','x']),['dnf','install','-y','x'])
   self.assertEqual(module.unattended(['pkg_add','x']),['pkg_add','-I','x'])
   self.assertEqual(module.unattended(['pacman','-S','--needed','x']),['pacman','-S','--noconfirm','--needed','x'])
   self.assertEqual(module.unattended(['rpm','--import','k']),['rpm','--import','k'])
 def test_chrome_helper_uses_arguments_without_shell(self):
  import time
  with tempfile.TemporaryDirectory() as tmp:
   directory=Path(tmp);record=directory/'arguments.json'
   browser=directory/'google-chrome-stable';browser.write_text('#!'+sys.executable+'\nimport json,os,sys\nfrom pathlib import Path\nPath(os.environ["PRISM_LAUNCH_RECORD"]).write_text(json.dumps(sys.argv[1:]))\n');browser.chmod(0o755)
   env=dict(os.environ,PATH=str(directory),PRISM_LAUNCH_RECORD=str(record))
   run=subprocess.run([sys.executable,str(ROOT/'omarchy-prism-chrome')],env=env,capture_output=True,text=True,timeout=5)
   self.assertEqual(run.returncode,0,run.stderr)
   until=time.monotonic()+3
   while not record.exists() and time.monotonic()<until:time.sleep(.01)
   self.assertEqual(json.loads(record.read_text()),['--new-window'])


 def test_optional_nvjpeg_artifact(self):
  spec=importlib.util.spec_from_file_location('nvjpeg_package',ROOT/'package.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
  with tempfile.TemporaryDirectory() as tmp:
   module.ROOT=Path(tmp);build=module.ROOT/'build';build.mkdir()
   previous=os.environ.pop('PRISM_BUILD_DIR',None);self.addCleanup(lambda:previous and os.environ.__setitem__('PRISM_BUILD_DIR',previous))
   metadata=build/'nvjpeg-build.json';binary=build/'libprism_nvjpeg.so'
   metadata.write_text('{"enabled":false}');binary.write_bytes(b'stale')
   self.assertIsNone(module.nvjpeg_artifact())
   metadata.write_text('{"enabled":true}')
   self.assertEqual(module.nvjpeg_artifact(),binary)
   binary.unlink()
   with self.assertRaises(ValueError):module.nvjpeg_artifact()
   metadata.unlink();prebuilt=module.ROOT/'prebuilt';prebuilt.mkdir()
   bundled=prebuilt/'libprism_nvjpeg.so';bundled.write_bytes(b'bundled')
   self.assertEqual(module.nvjpeg_artifact(),bundled)

if __name__=='__main__':unittest.main()

#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Validate the standalone public broadcast C consumer and its analysis-only closure."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


def check(report, minimal=False):
    assert report['schema'] == 1 and report['terminal'] == 'eof'
    assert report['format'] in ['ts188','ts192','ts204'] and report['inputBytes'] > 0
    assert report['source'] and report['epoch'] and report['requestRevision']
    assert report['requestedMask'] == 13 and report['observedMask'] & 1
    assert report['decoderEntries'] == 0
    assert report['backendEvidence'] == 'analysis-only-link-closure'
    assert report['retainedBytes'] <= report['retainedLimit'] == 64 * 1024 * 1024
    assert report['ingressGaps'] == 0 and report['eventGapReasons'] == 0
    assert len(report['inputSHA256']) == 64
    sequence = [event['sequence'] for event in report['events']]
    assert sequence == sorted(set(sequence))
    resources = [resource for module in report['modules'] for resource in module['resources']]
    assert len(resources) == report['bodyCount']
    assert len(report['events']) == report['eventCount']
    assert all(len(resource['sha256']) == 64 for resource in resources)
    if minimal:
        assert report['serviceCount'] == 1 and report['bitCount'] == 1
        assert any(component['componentTag'] == 64 and component['pid'] == 336 for component in report['components'])
        assert len(report['modules']) == 1 and report['modules'][0]['metadataCount'] == 2
        assert not report['acquisitionFailed']
        assert [resource['bytes'] for resource in resources] == [6, 4]
        assert [resource['sha256'] for resource in resources] == [hashlib.sha256(body).hexdigest() for body in [b'<bml/>', bytes([0,1,2,3])]]
        assert [event['kind'] for event in report['events']] == [0, 1]
    return True


def check_observation(report):
    assert report['schema']==1 and report['scenario']=='broadcast-observation'
    assert report['status']=='completed',report.get('failure')
    assert report['inputPolicy']=='repeated-finite-source'
    assert report['elapsedSeconds']>=3600 and report['replays']>0
    assert report['samples']>=30000 and report['clockAdvances']>=report['samples']*.9
    assert report['audioFrames']>0 and report['videoFrames']>0
    assert report['sourceUnchanged'] and len(report['sourceSHA256'])==64
    assert report['runtimeStart']==report['runtimeEnd'] and report['runtimeStart']
    assert report['peakChargedBytes']<=64*1024*1024
    assert report['peakModules']>0 and report['peakResources']>0
    assert report['latest']['scope']['ingressGaps']==0
    assert all(report['latest']['scope'][key]==0 for key in ['ingressCapacityDrops','ingressRetiredDrops','ingressBudgetDrops'])
    return True


def exercise(executable):
    from test_inspect import fixture
    from generate_broadcast_fixture import generate
    import os
    import signal
    import time
    executable = executable.resolve()
    libraries = [executable, executable.parents[2] / 'libkirino_analysis.dylib']
    for artifact in libraries:
        linked = subprocess.check_output(['otool', '-L', artifact], text=True)
        assert not any(name in linked for name in ['libav', 'libaribcaption', 'Metal.framework', 'CoreMedia.framework'])
        imports = subprocess.check_output(['nm', '-u', artifact], text=True)
        assert not any(name in imports for name in ['avcodec_open', 'kirino_decoder_create', 'MTLCreateSystem'])
    with tempfile.TemporaryDirectory(prefix='kirino-broadcast-consumer-') as temporary:
        root = Path(temporary); base = root/'base.ts'; source = root/'input.ts'; report = root/'report.json'
        base.write_bytes(fixture())
        generate(base, source, 1, 2, 1024, True)
        command = [str(executable), str(source), '--report', str(report)]
        subprocess.run(command, check=True, timeout=20)
        check(json.loads(report.read_text()), True)
        assert json.loads(report.read_text())['inputSHA256']==hashlib.sha256(source.read_bytes()).hexdigest()
        subprocess.run([*command,'--service','100'],check=True,timeout=20)
        check(json.loads(report.read_text()),True)
        subprocess.run([*command,'--service','101'],check=True,timeout=20)
        scoped=json.loads(report.read_text()); assert scoped['serviceCount']==0 and scoped['bodyCount']==0
        subprocess.run(command,check=True,timeout=20)
        original=source.read_bytes()
        alias=root/'alias.ts'; os.link(source,alias)
        for output in [source,alias]:
            result=subprocess.run([str(executable),str(source),'--report',str(output)],capture_output=True,timeout=20)
            assert result.returncode!=0 and source.read_bytes()==original,'report overwrote its input'
        alias.unlink()
        original=source.read_bytes()
        exact=subprocess.run([*command,'--max-bytes',str(len(original))],capture_output=True,timeout=20)
        assert exact.returncode==0 and json.loads(report.read_text())['terminal']=='eof'
        for stride in [192,204]:
            packets=[original[i:i+188] for i in range(0,len(original),188)]
            source.write_bytes(b''.join(b'\0'*4+packet if stride==192 else packet+b'\0'*16 for packet in packets))
            subprocess.run(command,check=True,timeout=20)
            wrapped=json.loads(report.read_text())
            assert wrapped['format']==f'ts{stride}' and wrapped['bodyCount']==2
        source.write_bytes(original)
        # The same public transaction owns every leaf, beyond an 8-bit ordinal.
        generate(base, source, 1, 257, 1)
        subprocess.run(command, check=True, timeout=20)
        many=json.loads(report.read_text())
        assert many['bodyCount']==257 and many['modules'][0]['metadataCount']==257
        assert [r['ordinal'] for r in many['modules'][0]['resources']]==list(range(257))
        generate(base, source, 1, 2, 1024, True)
        from generate_broadcast_fixture import psi, section, Packetizer
        from generate_apple_fixtures import checksum
        original=source.read_bytes()
        mismatched=bytearray()
        for offset in range(0,len(original),188):
            packet=original[offset:offset+188]; value=psi(packet)
            if value and value[0]==2:
                value=bytearray(value[:-4])
                descriptor=bytes.fromhex('fd0500071ff800')
                assert descriptor in value
                value=value.replace(descriptor,bytes.fromhex('fd0500071f0800'))
                value+=checksum(value,32,0x04c11db7,0xffffffff)
                packetizer=Packetizer(); pid=((packet[1]&31)<<8)|packet[2]
                packetizer.cc[pid]=packet[3]&15
                mismatched+=packetizer.packets(pid,value)
            else: mismatched+=packet
        source.write_bytes(mismatched)
        subprocess.run(command,check=True,timeout=20)
        assert json.loads(report.read_text())['bodyCount']==0
        empty=bytearray()
        for offset in range(0,len(original),188):
            packet=original[offset:offset+188]; value=psi(packet)
            if value and value[0]==0x3d:
                packetizer=Packetizer(); packetizer.cc[0x150]=packet[3]&15
                empty+=packetizer.packets(0x150,section(0x3d,0x2123,b'',1))
            else: empty+=packet
        source.write_bytes(empty)
        subprocess.run(command,check=True,timeout=20)
        empty_report=json.loads(report.read_text())
        assert empty_report['eventCount']==0 and empty_report['eventState']==2
        source.write_bytes(original)
        for arguments in [['--help'], [str(source), '--service', '-1', '--report', str(report)], [str(source), '--unknown', '1'], [str(root/'missing'), '--report', str(report)]]:
            result = subprocess.run([str(executable), *arguments], capture_output=True, timeout=10)
            assert (result.returncode == 0) == (arguments == ['--help'])
        fifo=root/'fifo'; os.mkfifo(fifo)
        assert subprocess.run([str(executable),str(fifo),'--report',str(report)],timeout=2).returncode != 0
        result = subprocess.run([*command, '--max-bytes', '188'], capture_output=True, timeout=10)
        assert result.returncode != 0 and json.loads(report.read_text())['terminal'] == 'byte-limit'
        large=root/'large.ts'; large.write_bytes(source.read_bytes()*20000)
        deadline_command=[str(executable),str(large),'--max-bytes',str(large.stat().st_size+1),'--report',str(report)]
        assert subprocess.run([*deadline_command,'--deadline-ms','1'],timeout=10).returncode != 0
        assert json.loads(report.read_text())['terminal']=='deadline'
        report.unlink()
        process=subprocess.Popen(deadline_command)
        end=time.monotonic()+5
        while not report.exists() and time.monotonic()<end: time.sleep(.001)
        time.sleep(.02); process.send_signal(signal.SIGINT)
        assert process.wait(timeout=10) != 0
        assert json.loads(report.read_text())['terminal']=='cancelled'
    print('PASS public broadcast consumer, minimal bodies/events, finite failure cases, decoder-free closure')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--report', type=Path)
    parser.add_argument('--minimal', action='store_true')
    parser.add_argument('--observation', action='store_true')
    parser.add_argument('--exercise', type=Path)
    args = parser.parse_args()
    try:
        if args.exercise: exercise(args.exercise)
        elif args.report:
            report=json.loads(args.report.read_text())
            if args.observation: check_observation(report)
            else: check(report,args.minimal)
            print('PASS broadcast consumer report')
        else: parser.error('--report or --exercise required')
    except (AssertionError, KeyError, ValueError, OSError, subprocess.SubprocessError) as error:
        parser.exit(1, f'FAIL broadcast consumer: {error}\n')


if __name__ == '__main__': main()

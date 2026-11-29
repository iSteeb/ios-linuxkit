#!/usr/bin/env python3
"""Finalise the App Store version via the App Store Connect API.

Uploads screenshots into each display slot, writes description / keywords /
promotional text / review notes, sets category + age rating, attaches the
approved build, and reports what (if anything) still blocks submission.

Credentials: ASC_KEY_ID / ASC_ISSUER_ID in env, key read from
~/.appstoreconnect/private_keys/AuthKey_<KEY_ID>.p8.
"""
import os, sys, time, json, urllib.request, urllib.error
sys.path.insert(0, '/Users/isteeb/work/ios-linuxkit/Distribution')
import asc_testflight as asc

BUNDLE = 'dev.isteeb.linuxkit'
VERSION = os.environ.get('ASC_VERSION', '1.0')
BUILD = os.environ.get('ASC_BUILD', '845')
SHOTS = os.path.expanduser('~/Downloads/termulator-shots')
META = f'{SHOTS}/metadata'
LOCALE = 'en-AU'
# App Store Connect screenshot display targets -> our folder
SLOTS = {
    'APP_IPHONE_67': f'{SHOTS}/iphone-large-1320x2868',   # Dynamic Island large (6.9")
    'APP_IPHONE_61': f'{SHOTS}/iphone-medium-1206x2622',  # Dynamic Island medium (6.3", REQUIRED)
    'APP_IPAD_PRO_3GEN_129': f'{SHOTS}/ipad-13-2064x2752', # iPad 13"
}
CATEGORY_PRIMARY = 'DEVELOPER_TOOLS'
CATEGORY_SECONDARY = 'UTILITIES'
AGE_RATING = 'SEVENTEEN_PLUS'   # users can install arbitrary packages; conservative
KEY_ID = os.environ.get('ASC_KEY_ID', 'FWTD9927FA')
ISSUER = os.environ.get('ASC_ISSUER_ID', 'c93c0481-0518-4ec3-b19e-b235260c0f91')
KEY_P8 = open(os.path.expanduser(f'~/.appstoreconnect/private_keys/AuthKey_{KEY_ID}.p8')).read()

import tempfile
with tempfile.TemporaryDirectory() as kd:
    c = asc.Client(KEY_ID, ISSUER, KEY_P8, kd)
    app = asc.find_app(c, BUNDLE)
    aid = app['id']
    print(f'app {app["attributes"]["name"]} ({aid}), locale {LOCALE}')

    # --- resolve the version + localization ---
    vers = c.request('GET', f'/apps/{aid}/appStoreVersions',
                     query={'filter[versionString]': VERSION, 'limit': 1})['data']
    if not vers:
        sys.exit(f'no appStoreVersion {VERSION}: create it in App Store Connect first')
    vid = vers[0]['id']
    vstate = vers[0]['attributes'].get('appStoreState') or vers[0]['attributes'].get('appVersionState')
    print(f'version {VERSION} ({vid}) state={vstate}')

    locs = c.request('GET', f'/appStoreVersions/{vid}/appStoreVersionLocalizations')['data']
    loc = next((l for l in locs if l['attributes'].get('locale') == LOCALE), None) or \
          next((l for l in locs if l['attributes'].get('locale') == 'en-US'), None)
    if loc is None:
        loc = c.request('POST', '/appStoreVersionLocalizations', body={'data': {
            'type': 'appStoreVersionLocalizations',
            'attributes': {'locale': LOCALE},
            'relationships': {'appStoreVersion': {'data': {'type': 'appStoreVersions', 'id': vid}}}}})['data']
    lid = loc['id']
    llocale = loc['attributes']['locale']
    print(f'localization {lid} ({llocale})')

    # --- screenshots per slot (replace existing) ---
    for target, folder in SLOTS.items():
        if not os.path.isdir(folder):
            print(f'  {target}: folder missing, skipped'); continue
        files = sorted(f for f in os.listdir(folder) if f.endswith('.png'))
        if not files:
            print(f'  {target}: no files, skipped'); continue
        existing = [s for s in c.request('GET', f'/appStoreVersionLocalizations/{lid}/appScreenshotSets',
                                           query={'limit': 50})['data']
                    if s['attributes'].get('screenshotDisplayType') == target]
        for ex in existing:
            c.request('DELETE', f'/appScreenshotSets/{ex["id"]}')
        cset = c.request('POST', '/appScreenshotSets', body={'data': {
            'type': 'appScreenshotSets',
            'attributes': {'screenshotDisplayType': target},
            'relationships': {'appStoreVersionLocalization': {'data': {'type': 'appStoreVersionLocalizations', 'id': lid}}}}})['data']
        sid = cset['id']
        order = 0
        for f in files:
            data = open(f'{folder}/{f}', 'rb').read()
            shot = c.request('POST', '/appScreenshots', body={'data': {
                'type': 'appScreenshots',
                'attributes': {'fileName': f, 'fileSize': len(data)},
                'relationships': {'appScreenshotSet': {'data': {'type': 'appScreenshotSets', 'id': sid}}}}})['data']
            ops = shot['attributes'].get('uploadOperations') or []
            if not ops:
                sys.exit(f'reservation for {f} carried no upload operations')
            for op in ops:
                req = urllib.request.Request(op['url'], data=data, method=op['method'],
                                             headers={'Content-Type': 'image/png'})
                for h in op.get('requestHeaders', []):
                    req.add_header(h['name'], h['value'])
                urllib.request.urlopen(req).read()
            c.request('PATCH', f'/appScreenshots/{shot["id"]}', body={'data': {
                'type': 'appScreenshots', 'id': shot['id'],
                'attributes': {'uploaded': True}}})
            order += 1
        print(f'  {target}: {order} screenshots uploaded')
        # poll until processed
        for _ in range(40):
            time.sleep(5)
            shots = c.request('GET', f'/appScreenshotSets/{sid}/appScreenshots')['data']
            states = {s['attributes'].get('assetDeliveryState', {}).get('state') for s in shots}
            if states <= {'COMPLETE'}:
                break
        print(f'  {target}: delivery {states}')

    # --- text metadata ---
    attrs = {
        'description': open(f'{META}/description.txt').read(),
        'keywords': open(f'{META}/keywords.txt').read().strip(),
        'promotionalText': open(f'{META}/promotional.txt').read().strip(),
        'marketingUrl': 'https://github.com/iSteeb/ios-linuxkit',
        'supportUrl': 'https://github.com/iSteeb/ios-linuxkit/issues',
    }
    c.request('PATCH', f'/appStoreVersionLocalizations/{lid}', body={'data': {
        'type': 'appStoreVersionLocalizations', 'id': lid, 'attributes': attrs}})
    print('text metadata written')

    # --- review notes (appStoreReviewDetail; to-one relationship -> dict) ---
    rd = c.request('GET', f'/appStoreVersions/{vid}/appStoreReviewDetail').get('data')
    notes = open(f'{META}/review_notes.txt').read()
    # Reviewer contact details are required; supply via env, never hard-coded.
    contact = {k: os.environ[k] for k in ('ASC_CONTACT_FIRST', 'ASC_CONTACT_LAST', 'ASC_CONTACT_EMAIL', 'ASC_CONTACT_PHONE')}
    for k, v in contact.items():
        if not v.strip():
            sys.exit(f'missing env {k}')
    review_attrs = {'notes': notes, 'contactFirstName': contact['ASC_CONTACT_FIRST'],
                    'contactLastName': contact['ASC_CONTACT_LAST'],
                    'contactEmail': contact['ASC_CONTACT_EMAIL'],
                    'contactPhone': contact['ASC_CONTACT_PHONE']}
    if rd:
        rid = rd['id']
        c.request('PATCH', f'/appStoreReviewDetails/{rid}', body={'data': {
            'type': 'appStoreReviewDetails', 'id': rid, 'attributes': review_attrs}})
        print('review notes updated')
    else:
        c.request('POST', '/appStoreReviewDetails', body={'data': {
            'type': 'appStoreReviewDetails',
            'attributes': review_attrs,
            'relationships': {'appStoreVersion': {'data': {'type': 'appStoreVersions', 'id': vid}}}}})
        print('review notes created')

    # --- category (linkage relationships) + age rating (its own resource) ---
    r = c.request('GET', f'/apps/{aid}/appInfos', query={'include': 'ageRatingDeclaration'})
    info = r['data'][0]
    iid = info['id']
    c.request('PATCH', f'/appInfos/{iid}', body={'data': {
        'type': 'appInfos', 'id': iid,
        'relationships': {
            'primaryCategory': {'data': {'type': 'appCategories', 'id': CATEGORY_PRIMARY}},
            'secondaryCategory': {'data': {'type': 'appCategories', 'id': CATEGORY_SECONDARY}}}}})
    age = next((x for x in r.get('included', []) if x['type'] == 'ageRatingDeclaration'), None)
    if age:
        arid = age['id']
        c.request('PATCH', f'/ageRatingDeclarations/{arid}', body={'data': {
            'type': 'ageRatingDeclarations', 'id': arid,
            'attributes': {
                'alcoholTobaccoOrDrugUse': 'NONE',
                'contests': 'NONE',
                'gamblingSimulated': 'NONE',
                'medicalOrTreatmentInformation': 'NONE',
                'profanityOrCrudeHumor': 'NONE',
                'sexualContentGraphicAndNudity': 'NONE',
                'sexualContentOrNudity': 'NONE',
                'horrorOrFearThemes': 'NONE',
                'matureOrSuggestiveThemes': 'NONE',
                'violenceCartoonOrFantasy': 'NONE',
                'violenceRealistic': 'NONE',
                'violenceRealisticProlongedGraphicOrSadistic': 'NONE',
                'kidsAgeBand': 'NONE',
                'seventeenPlus': True,
            }}})
        print('age rating declaration set (17+, no restricted content; 17+ because users can install arbitrary packages)')
    else:
        print('WARNING: no ageRatingDeclaration on the appInfo; set it in App Store Connect')
    print(f'category {CATEGORY_PRIMARY}/{CATEGORY_SECONDARY}')

    # --- attach the build ---
    builds = c.request('GET', '/builds', query={'filter[app]': aid, 'filter[version]': BUILD, 'limit': 1})['data']
    if not builds:
        sys.exit(f'build {BUILD} not found')
    c.request('PATCH', f'/appStoreVersions/{vid}', body={'data': {
        'type': 'appStoreVersions', 'id': vid,
        'relationships': {'build': {'data': {'type': 'builds', 'id': builds[0]['id']}}}}})
    print(f'build {BUILD} attached to version {VERSION}')
    print('DONE')

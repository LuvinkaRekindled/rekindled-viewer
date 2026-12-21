/**
 * @file llfilepicker.cpp
 * @brief OS-specific file picker
 *
 * $LicenseInfo:firstyear=2001&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2010, Linden Research, Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * Linden Research, Inc., 945 Battery Street, San Francisco, CA  94111  USA
 * $/LicenseInfo$
 */

#include "llviewerprecompiledheaders.h"

#include "llfilepicker.h"
#include "llworld.h"
#include "llviewerwindow.h"
#include "llkeyboard.h"
#include "lldir.h"
#include "llframetimer.h"
#include "lltrans.h"
#include "llviewercontrol.h"
#include "llwindow.h"   // beforeDialog()

#undef LL_GTK
#if LL_SDL
#include "llwindowsdl.h" // for some X/GTK utils to help with filepickers
#endif // LL_SDL

#ifdef LL_FLTK
  #include "FL/Fl.H"
  #include "FL/Fl_Native_File_Chooser.H"
#endif

#if LL_LINUX
#include "llhttpconstants.h"    // file picker uses some of thes constants on Linux
#endif

//
// Globals
//

LLFilePicker LLFilePicker::sInstance;

#if LL_WINDOWS
#define SOUND_FILTER L"Sounds (*.wav)\0*.wav\0"
#define IMAGE_FILTER L"Images (*.tga; *.bmp; *.jpg; *.jpeg; *.png)\0*.tga;*.bmp;*.jpg;*.jpeg;*.png\0"
#define ANIM_FILTER L"Animations (*.bvh; *.anim)\0*.bvh;*.anim\0"
#define COLLADA_FILTER L"Scene (*.dae)\0*.dae\0"
#define GLTF_FILTER L"glTF (*.gltf; *.glb)\0*.gltf;*.glb\0"
#define XML_FILTER L"XML files (*.xml)\0*.xml\0"
#define SLOBJECT_FILTER L"Objects (*.slobject)\0*.slobject\0"
#define RAW_FILTER L"RAW files (*.raw)\0*.raw\0"
#define MODEL_FILTER L"Model files (*.dae, *.gltf, *.glb)\0*.dae;*.gltf;*.glb\0"
#define MATERIAL_FILTER L"GLTF Files (*.gltf; *.glb)\0*.gltf;*.glb\0"
#define HDRI_FILTER L"HDRI Files (*.exr)\0*.exr\0"
#define MATERIAL_TEXTURES_FILTER L"GLTF Import (*.gltf; *.glb; *.tga; *.bmp; *.jpg; *.jpeg; *.png)\0*.gltf;*.glb;*.tga;*.bmp;*.jpg;*.jpeg;*.png\0"
#define SCRIPT_FILTER L"Script files (*.lsl)\0*.lsl\0"
#define DICTIONARY_FILTER L"Dictionary files (*.dic; *.xcu)\0*.dic;*.xcu\0"
// <FS:CR> Import filter
//#define IMPORT_FILTER L"Import (*.oxp; *.hpa)\0*.oxp;*.hpa\0"
#define IMPORT_FILTER L"Import (*.oxp)\0*.oxp\0"
// </FS:CR>
#define EXE_FILTER L"Programs (*.exe)\0*.exe\0" // <FS:LO> fix file picker EXE filtering
#endif

#ifdef LL_DARWIN
#include "llfilepicker_mac.h"
//#include <boost/algorithm/string/predicate.hpp>
#endif

//
// Implementation
//
LLFilePicker::LLFilePicker()
    : mCurrentFile(0),
      mLocked(false)

{
    reset();

#if LL_WINDOWS
    mOFN.lStructSize = sizeof(OPENFILENAMEW);
    mOFN.hwndOwner = NULL;  // Set later
    mOFN.hInstance = NULL;
    mOFN.lpstrCustomFilter = NULL;
    mOFN.nMaxCustFilter = 0;
    mOFN.lpstrFile = NULL;                          // set in open and close
    mOFN.nMaxFile = LL_MAX_PATH;
    mOFN.lpstrFileTitle = NULL;
    mOFN.nMaxFileTitle = 0;
    mOFN.lpstrInitialDir = NULL;
    mOFN.lpstrTitle = NULL;
    mOFN.Flags = 0;                                 // set in open and close
    mOFN.nFileOffset = 0;
    mOFN.nFileExtension = 0;
    mOFN.lpstrDefExt = NULL;
    mOFN.lCustData = 0L;
    mOFN.lpfnHook = NULL;
    mOFN.lpTemplateName = NULL;
    mFilesW[0] = '\0';
#elif LL_DARWIN
    mPickOptions = 0;
#endif

}

LLFilePicker::~LLFilePicker()
{
    // nothing
}

// utility function to check if access to local file system via file browser
// is enabled and if not, tidy up and indicate we're not allowed to do this.
bool LLFilePicker::check_local_file_access_enabled()
{
    // if local file browsing is turned off, return without opening dialog
    bool local_file_system_browsing_enabled = gSavedSettings.getBOOL("LocalFileSystemBrowsingEnabled");
    if ( ! local_file_system_browsing_enabled )
    {
        mFiles.clear();
        return false;
    }

    return true;
}

const std::string LLFilePicker::getFirstFile()
{
    mCurrentFile = 0;
    return getNextFile();
}

const std::string LLFilePicker::getNextFile()
{
    if (mCurrentFile >= getFileCount())
    {
        mLocked = false;
        return std::string();
    }
    else
    {
        return mFiles[mCurrentFile++];
    }
}

const std::string LLFilePicker::getCurFile()
{
    if (mCurrentFile >= getFileCount())
    {
        mLocked = false;
        return std::string();
    }
    else
    {
        return mFiles[mCurrentFile];
    }
}

void LLFilePicker::reset()
{
    mLocked = false;
    mFiles.clear();
    mCurrentFile = 0;
}

#if LL_WINDOWS

bool LLFilePicker::setupFilter(ELoadFilter filter)
{
    bool res = true;
    switch (filter)
    {
    case FFLOAD_ALL:
        // <FS:LO> fix file picker EXE filtering
        mOFN.lpstrFilter = L"All Files (*.*)\0*.*\0" \
        SOUND_FILTER \
        IMAGE_FILTER \
        ANIM_FILTER \
        MATERIAL_FILTER \
        L"\0";
        break;
    case FFLOAD_EXE:
        // <FS:LO> fix file picker EXE filtering
        /*mOFN.lpstrFilter = L"All Files (*.*)\0*.*\0" \
        SOUND_FILTER \
        IMAGE_FILTER \
        ANIM_FILTER \*/
        mOFN.lpstrFilter = EXE_FILTER \
            L"\0";
        break;
    case FFLOAD_WAV:
        mOFN.lpstrFilter = SOUND_FILTER \
            L"\0";
        break;
    case FFLOAD_IMAGE:
        mOFN.lpstrFilter = IMAGE_FILTER \
            L"\0";
        break;
    case FFLOAD_ANIM:
        mOFN.lpstrFilter = ANIM_FILTER \
            L"\0";
        break;
    case FFLOAD_GLTF:
        mOFN.lpstrFilter = GLTF_FILTER \
            L"\0";
        break;
    case FFLOAD_COLLADA:
        mOFN.lpstrFilter = COLLADA_FILTER \
            L"\0";
        break;
    case FFLOAD_XML:
        mOFN.lpstrFilter = XML_FILTER \
            L"\0";
        break;
    case FFLOAD_SLOBJECT:
        mOFN.lpstrFilter = SLOBJECT_FILTER \
            L"\0";
        break;
    case FFLOAD_RAW:
        mOFN.lpstrFilter = RAW_FILTER \
            L"\0";
        break;
    case FFLOAD_MODEL:
        mOFN.lpstrFilter = MODEL_FILTER \
            COLLADA_FILTER \
            MATERIAL_FILTER \
            L"\0";
        break;
    case FFLOAD_MATERIAL:
        mOFN.lpstrFilter = MATERIAL_FILTER \
            L"\0";
        break;
    case FFLOAD_MATERIAL_TEXTURE:
        mOFN.lpstrFilter = MATERIAL_TEXTURES_FILTER \
            MATERIAL_FILTER \
            IMAGE_FILTER \
            L"\0";
        break;
    case FFLOAD_HDRI:
        mOFN.lpstrFilter = HDRI_FILTER \
            L"\0";
        break;
    case FFLOAD_SCRIPT:
        mOFN.lpstrFilter = SCRIPT_FILTER \
            L"\0";
        break;
    case FFLOAD_DICTIONARY:
        mOFN.lpstrFilter = DICTIONARY_FILTER \
            L"\0";
        break;
// <FS:CR> Import filter
    case FFLOAD_IMPORT:
        mOFN.lpstrFilter = IMPORT_FILTER \
            L"\0";
        break;
// </FS:CR>
    default:
        res = false;
        break;
    }
    return res;
}

bool LLFilePicker::getOpenFile(ELoadFilter filter, bool blocking)
{
    if (mLocked)
    {
        return false;
    }
    bool success = false;

    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    // don't provide default file selection
    mFilesW[0] = '\0';

    mOFN.hwndOwner = (HWND)gViewerWindow->getPlatformWindow();
    mOFN.lpstrFile = mFilesW;
    mOFN.nMaxFile = SINGLE_FILENAME_BUFFER_SIZE;
    mOFN.Flags = OFN_HIDEREADONLY | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR ;
    mOFN.nFilterIndex = 1;

    setupFilter(filter);

    if (blocking)
    {
        // Modal, so pause agent
        send_agent_pause();
    }

    reset();

    // NOTA BENE: hitting the file dialog triggers a window focus event, destroying the selection manager!!
    success = GetOpenFileName(&mOFN);
    if (success)
    {
        std::string filename = ll_convert<std::string>(std::wstring(mFilesW));
        mFiles.push_back(filename);
    }

    if (blocking)
    {
        send_agent_resume();
        // Account for the fact that the app has been stalled.
        LLFrameTimer::updateFrameTime();
    }

    return success;
}

bool LLFilePicker::getOpenFileModeless(ELoadFilter filter,
                                       void (*callback)(bool, std::vector<std::string> &, void*),
                                       void *userdata)
{
    // not supposed to be used yet, use LLFilePickerThread
    LL_ERRS() << "NOT IMPLEMENTED" << LL_ENDL;
    return false;
}

bool LLFilePicker::getMultipleOpenFiles(ELoadFilter filter, bool blocking)
{
    if( mLocked )
    {
        return false;
    }
    bool success = false;

    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    // don't provide default file selection
    mFilesW[0] = '\0';

    mOFN.hwndOwner = (HWND)gViewerWindow->getPlatformWindow();
    mOFN.lpstrFile = mFilesW;
    mOFN.nFilterIndex = 1;
    mOFN.nMaxFile = FILENAME_BUFFER_SIZE;
    mOFN.Flags = OFN_HIDEREADONLY | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR |
        OFN_EXPLORER | OFN_ALLOWMULTISELECT;

    setupFilter(filter);

    reset();

    if (blocking)
    {
        // Modal, so pause agent
        send_agent_pause();
    }

    // NOTA BENE: hitting the file dialog triggers a window focus event, destroying the selection manager!!
    success = GetOpenFileName(&mOFN); // pauses until ok or cancel.
    if( success )
    {
        // The getopenfilename api doesn't tell us if we got more than
        // one file, so we have to test manually by checking string
        // lengths.
        if( wcslen(mOFN.lpstrFile) > mOFN.nFileOffset ) /*Flawfinder: ignore*/
        {
            std::string filename = ll_convert<std::string>(std::wstring(mFilesW));
            mFiles.push_back(filename);
        }
        else
        {
            mLocked = true;
            WCHAR* tptrw = mFilesW;
            std::string dirname;
            while(1)
            {
                if (*tptrw == 0 && *(tptrw+1) == 0) // double '\0'
                    break;
                if (*tptrw == 0)
                    tptrw++; // shouldn't happen?
                std::string filename = ll_convert<std::string>(std::wstring(tptrw));
                if (dirname.empty())
                    dirname = filename + "\\";
                else
                    mFiles.push_back(dirname + filename);
                tptrw += wcslen(tptrw);
            }
        }
    }

    if (blocking)
    {
        send_agent_resume();
    }

    // Account for the fact that the app has been stalled.
    LLFrameTimer::updateFrameTime();
    return success;
}

bool LLFilePicker::getMultipleOpenFilesModeless(ELoadFilter filter,
                                                void (*callback)(bool, std::vector<std::string> &, void*),
                                                void *userdata )
{
    // not supposed to be used yet, use LLFilePickerThread
    LL_ERRS() << "NOT IMPLEMENTED" << LL_ENDL;
    return false;
}

bool LLFilePicker::getSaveFile(ESaveFilter filter, const std::string& filename, bool blocking)
{
    if( mLocked )
    {
        return false;
    }
    bool success = false;

    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    mOFN.lpstrFile = mFilesW;
    if (!filename.empty())
    {
        std::wstring tstring = ll_convert<std::wstring>(filename);
        wcsncpy(mFilesW, tstring.c_str(), FILENAME_BUFFER_SIZE);    }   /*Flawfinder: ignore*/
    else
    {
        mFilesW[0] = '\0';
    }
    mOFN.hwndOwner = (HWND)gViewerWindow->getPlatformWindow();

    switch( filter )
    {
    case FFSAVE_ALL:
        mOFN.lpstrDefExt = NULL;
        mOFN.lpstrFilter =
            L"All Files (*.*)\0*.*\0" \
            L"WAV Sounds (*.wav)\0*.wav\0" \
            L"Targa, Bitmap Images (*.tga; *.bmp)\0*.tga;*.bmp\0" \
            L"\0";
        break;
    case FFSAVE_WAV:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.wav", FILENAME_BUFFER_SIZE);    /*Flawfinder: ignore*/
        }
        mOFN.lpstrDefExt = L"wav";
        mOFN.lpstrFilter =
            L"WAV Sounds (*.wav)\0*.wav\0" \
            L"\0";
        break;
    case FFSAVE_TGA:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.tga", FILENAME_BUFFER_SIZE);    /*Flawfinder: ignore*/
        }
        mOFN.lpstrDefExt = L"tga";
        mOFN.lpstrFilter =
            L"Targa Images (*.tga)\0*.tga\0" \
            L"\0";
        break;
    case FFSAVE_BMP:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.bmp", FILENAME_BUFFER_SIZE);    /*Flawfinder: ignore*/
        }
        mOFN.lpstrDefExt = L"bmp";
        mOFN.lpstrFilter =
            L"Bitmap Images (*.bmp)\0*.bmp\0" \
            L"\0";
        break;
    case FFSAVE_PNG:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.png", FILENAME_BUFFER_SIZE);    /*Flawfinder: ignore*/
        }
        mOFN.lpstrDefExt = L"png";
        mOFN.lpstrFilter =
            L"PNG Images (*.png)\0*.png\0" \
            L"\0";
        break;
    case FFSAVE_TGAPNG:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.png", FILENAME_BUFFER_SIZE);    /*Flawfinder: ignore*/
            //PNG by default
        }
        mOFN.lpstrDefExt = L"png";
        mOFN.lpstrFilter =
            L"PNG Images (*.png)\0*.png\0" \
            L"Targa Images (*.tga)\0*.tga\0" \
            L"\0";
        break;

    case FFSAVE_JPEG:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.jpeg", FILENAME_BUFFER_SIZE);   /*Flawfinder: ignore*/
        }
        mOFN.lpstrDefExt = L"jpg";
        mOFN.lpstrFilter =
            L"JPEG Images (*.jpg *.jpeg)\0*.jpg;*.jpeg\0" \
            L"\0";
        break;
    case FFSAVE_AVI:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.avi", FILENAME_BUFFER_SIZE);    /*Flawfinder: ignore*/
        }
        mOFN.lpstrDefExt = L"avi";
        mOFN.lpstrFilter =
            L"AVI Movie File (*.avi)\0*.avi\0" \
            L"\0";
        break;
    case FFSAVE_ANIM:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.xaf", FILENAME_BUFFER_SIZE);    /*Flawfinder: ignore*/
        }
        mOFN.lpstrDefExt = L"xaf";
        mOFN.lpstrFilter =
            L"XAF Anim File (*.xaf)\0*.xaf\0" \
            L"\0";
        break;
    case FFSAVE_GLTF:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.gltf", FILENAME_BUFFER_SIZE);   /*Flawfinder: ignore*/
        }
        mOFN.lpstrDefExt = L"gltf";
        mOFN.lpstrFilter =
            L"glTF Asset File (*.gltf)\0*.gltf\0" \
            L"\0";
        break;
    case FFSAVE_XML:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.xml", FILENAME_BUFFER_SIZE);    /*Flawfinder: ignore*/
        }

        mOFN.lpstrDefExt = L"xml";
        mOFN.lpstrFilter =
            L"XML File (*.xml)\0*.xml\0" \
            L"\0";
        break;
    case FFSAVE_COLLADA:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.dae", FILENAME_BUFFER_SIZE);    /*Flawfinder: ignore*/
        }
        mOFN.lpstrDefExt = L"dae";
        mOFN.lpstrFilter =
            L"COLLADA File (*.dae)\0*.dae\0" \
            L"\0";
        break;
    case FFSAVE_RAW:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.raw", FILENAME_BUFFER_SIZE);    /*Flawfinder: ignore*/
        }
        mOFN.lpstrDefExt = L"raw";
        mOFN.lpstrFilter =  RAW_FILTER \
                            L"\0";
        break;
    case FFSAVE_J2C:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.j2c", FILENAME_BUFFER_SIZE);
        }
        mOFN.lpstrDefExt = L"j2c";
        mOFN.lpstrFilter =
            L"Compressed Images (*.j2c)\0*.j2c\0" \
            L"\0";
        break;
    case FFSAVE_SCRIPT:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.lsl", FILENAME_BUFFER_SIZE);
        }
        mOFN.lpstrDefExt = L"txt";
        mOFN.lpstrFilter = L"LSL Files (*.lsl)\0*.lsl\0" L"\0";
        break;

// <Firestorm>
    case FFSAVE_BEAM:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.xml", FILENAME_BUFFER_SIZE);    /*Flawfinder: ignore*/
        }
        mOFN.lpstrDefExt = L"xml";
        mOFN.lpstrFilter =
            L"XML File (*.xml)\0*.xml\0" \
            L"\0";
        break;
    case FFSAVE_EXPORT:
        if (filename.empty())
        {
            wcsncpy( mFilesW,L"untitled.oxp", FILENAME_BUFFER_SIZE);
        }
        mOFN.lpstrDefExt = L"oxp";
        mOFN.lpstrFilter = L"OXP Backup Files (*.oxp)\0*.oxp\0" L"\0";
        break;
    case FFSAVE_CSV:
        if (filename.empty())
        {
            wcsncpy( mFilesW, L"untitled.csv", FILENAME_BUFFER_SIZE);
        }
        mOFN.lpstrDefExt = L".csv";
        mOFN.lpstrFilter =
        L"Comma seperated values (*.csv)\0*.csv\0" \
        L"\0";
        break;
// </Firestorm>
    default:
        return false;
    }


    mOFN.nMaxFile = SINGLE_FILENAME_BUFFER_SIZE;
    mOFN.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST;

    reset();

    if (blocking)
    {
        // Modal, so pause agent
        send_agent_pause();
    }

    {
        // NOTA BENE: hitting the file dialog triggers a window focus event, destroying the selection manager!!
        try
        {
            success = GetSaveFileName(&mOFN);
            if (success)
            {
                std::string filename = ll_convert<std::string>(std::wstring(mFilesW));
                mFiles.push_back(filename);
            }
        }
        catch (...)
        {
            LOG_UNHANDLED_EXCEPTION("");
        }
        gKeyboard->resetKeys();
    }

    if (blocking)
    {
        send_agent_resume();
    }

    // Account for the fact that the app has been stalled.
    LLFrameTimer::updateFrameTime();
    return success;
}

bool LLFilePicker::getSaveFileModeless(ESaveFilter filter,
                                       const std::string& filename,
                                       void (*callback)(bool, std::string&, void*),
                                       void *userdata)
{
    // not supposed to be used yet, use LLFilePickerThread
    LL_ERRS() << "NOT IMPLEMENTED" << LL_ENDL;
    return false;
}

#elif LL_DARWIN

std::unique_ptr<std::vector<std::string>> LLFilePicker::navOpenFilterProc(ELoadFilter filter) //(AEDesc *theItem, void *info, void *callBackUD, NavFilterModes filterMode)
{
    std::unique_ptr<std::vector<std::string>> allowedv(new std::vector< std::string >);
    switch(filter)
    {
        case FFLOAD_ALL:
        case FFLOAD_EXE:
            allowedv->push_back("app");
            allowedv->push_back("exe");
            allowedv->push_back("wav");
            allowedv->push_back("bvh");
            allowedv->push_back("anim");
            allowedv->push_back("dae");
            allowedv->push_back("raw");
            allowedv->push_back("lsl");
            allowedv->push_back("dic");
            allowedv->push_back("xcu");
            allowedv->push_back("gif");
            allowedv->push_back("gltf");
            allowedv->push_back("glb");
            allowedv->push_back("xml");
            // <FS:CR> Import filter
            allowedv->push_back("oxp");
            //allowedv->push_back("hpa");
            // </FS:CR>
        case FFLOAD_IMAGE:
            allowedv->push_back("jpg");
            allowedv->push_back("jpeg");
            allowedv->push_back("bmp");
            allowedv->push_back("tga");
            allowedv->push_back("bmpf");
            allowedv->push_back("tpic");
            allowedv->push_back("png");
            break;
            break;
        case FFLOAD_WAV:
            allowedv->push_back("wav");
            break;
        case FFLOAD_ANIM:
            allowedv->push_back("bvh");
            allowedv->push_back("anim");
            break;
        case FFLOAD_GLTF:
        case FFLOAD_MATERIAL:
            allowedv->push_back("gltf");
            allowedv->push_back("glb");
            break;
        case FFLOAD_HDRI:
            allowedv->push_back("exr");
            break;
        case FFLOAD_MODEL:
            allowedv->push_back("gltf");
            allowedv->push_back("glb");
        case FFLOAD_COLLADA:
            allowedv->push_back("dae");
            break;
        case FFLOAD_XML:
            allowedv->push_back("xml");
            break;
        case FFLOAD_RAW:
            allowedv->push_back("raw");
            break;
        case FFLOAD_SCRIPT:
            allowedv->push_back("lsl");
            break;
        case FFLOAD_DICTIONARY:
            allowedv->push_back("dic");
            allowedv->push_back("xcu");
            break;
        case FFLOAD_DIRECTORY:
            break;
        // <FS:CR> Import filter
        case FFLOAD_IMPORT:
            allowedv->push_back("oxp");
            //allowedv->push_back("hpa");
            break;
        // </FS:CR>
        default:
            LL_WARNS() << "Unsupported format." << LL_ENDL;
    }

    return allowedv;
}

bool LLFilePicker::doNavChooseDialog(ELoadFilter filter)
{
    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    gViewerWindow->getWindow()->beforeDialog();

    std::unique_ptr<std::vector<std::string>> allowed_types = navOpenFilterProc(filter);

    std::unique_ptr<std::vector<std::string>> filev  = doLoadDialog(allowed_types.get(),
                                                    mPickOptions);

    gViewerWindow->getWindow()->afterDialog();


    if (filev && filev->size() > 0)
    {
        mFiles.insert(mFiles.end(), filev->begin(), filev->end());
        return true;
    }

    return false;
}

bool LLFilePicker::doNavChooseDialogModeless(ELoadFilter filter,
                                                void (*callback)(bool, std::vector<std::string> &,void*),
                                                void *userdata)
{
    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    std::unique_ptr<std::vector<std::string>> allowed_types=navOpenFilterProc(filter);

    doLoadDialogModeless(allowed_types.get(),
                                                    mPickOptions,
                                                    callback,
                                                    userdata);

    return true;
}

void set_nav_save_data(LLFilePicker::ESaveFilter filter, std::string &extension, std::string &type, std::string &creator)
{
    switch (filter)
    {
        case LLFilePicker::FFSAVE_WAV:
            type = "WAVE";
            creator = "TVOD";
            extension = "wav";
            break;
        case LLFilePicker::FFSAVE_TGA:
            type = "TPIC";
            creator = "prvw";
            extension = "tga";
            break;
        case LLFilePicker::FFSAVE_TGAPNG:
            type = "PNG";
            creator = "prvw";
            extension = "png,tga";
            break;
        case LLFilePicker::FFSAVE_BMP:
            type = "BMPf";
            creator = "prvw";
            extension = "bmp";
            break;
        case LLFilePicker::FFSAVE_JPEG:
            type = "JPEG";
            creator = "prvw";
            extension = "jpeg";
            break;
        case LLFilePicker::FFSAVE_PNG:
            type = "PNG ";
            creator = "prvw";
            extension = "png";
            break;
        case LLFilePicker::FFSAVE_AVI:
            type = "\?\?\?\?";
            creator = "\?\?\?\?";
            extension = "mov";
            break;

        case LLFilePicker::FFSAVE_ANIM:
            type = "\?\?\?\?";
            creator = "\?\?\?\?";
            extension = "xaf";
            break;
        case LLFilePicker::FFSAVE_GLTF:
            type = "\?\?\?\?";
            creator = "\?\?\?\?";
            extension = "gltf";
            break;

        // <FS:TS> Compile fix
        //case LLFilePicker::FFSAVE_XML:
        //    type = "\?\?\?\?";
        //    creator = "\?\?\?\?";
        //    extension = "xml";
        //    break;
        // </FS:TS> Compile fix

        case LLFilePicker::FFSAVE_RAW:
            type = "\?\?\?\?";
            creator = "\?\?\?\?";
            extension = "raw";
            break;

        case LLFilePicker::FFSAVE_J2C:
            type = "\?\?\?\?";
            creator = "prvw";
            extension = "j2c";
            break;

        case LLFilePicker::FFSAVE_SCRIPT:
            type = "LSL ";
            creator = "\?\?\?\?";
            extension = "lsl";
            break;

        // <FS:CR> Export filter
        case LLFilePicker::FFSAVE_EXPORT:
            type = "OXP ";
            creator = "\?\?\?\?";
            extension = "oxp";
            break;
        case LLFilePicker::FFSAVE_COLLADA:
            type = "DAE ";
            creator = "\?\?\?\?";
            extension = "dae";
            break;
        // <FS:CR> CSV Filter
        case LLFilePicker::FFSAVE_CSV:
            type = "CSV ";
            creator = "\?\?\?\?";
            extension = "csv";
            break;
        // </FS:CR>
        case LLFilePicker::FFSAVE_BEAM:
        case LLFilePicker::FFSAVE_XML:
            type = "XML ";
            creator = "\?\?\?\?";
            extension = "xml";
            break;

        case LLFilePicker::FFSAVE_ALL:
        default:
            type = "\?\?\?\?";
            creator = "\?\?\?\?";
            extension = "";
            break;
    }
}

bool LLFilePicker::doNavSaveDialog(ESaveFilter filter, const std::string& filename)
{
    // Setup the type, creator, and extension
    std::string     extension, type, creator;

    set_nav_save_data(filter, extension, type, creator);

    std::string namestring = filename;
    if (namestring.empty()) namestring="Untitled";

    gViewerWindow->getWindow()->beforeDialog();

    // Run the dialog
    std::unique_ptr<std::string> filev = doSaveDialog(&namestring,
                 &type,
                 &creator,
                 &extension,
                 mPickOptions);

    gViewerWindow->getWindow()->afterDialog();

    if ( filev && !filev->empty() )
    {
        mFiles.push_back(*filev);
        return true;
    }

    return false;
}

bool LLFilePicker::doNavSaveDialogModeless(ESaveFilter filter,
                                              const std::string& filename,
                                              void (*callback)(bool, std::string&, void*),
                                              void *userdata)
{
    // Setup the type, creator, and extension
    std::string        extension, type, creator;

    set_nav_save_data(filter, extension, type, creator);

    std::string namestring = filename;
    if (namestring.empty()) namestring="Untitled";

    // Run the dialog
    doSaveDialogModeless(&namestring,
                 &type,
                 &creator,
                 &extension,
                 mPickOptions,
                 callback,
                 userdata);
    return true;
}

bool LLFilePicker::getOpenFile(ELoadFilter filter, bool blocking)
{
    if( mLocked )
        return false;

    bool success = false;

    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    reset();

    mPickOptions &= ~F_MULTIPLE;
    mPickOptions |= F_FILE;

    if (filter == FFLOAD_DIRECTORY) //This should only be called from lldirpicker.
    {
        mPickOptions |= ( F_NAV_SUPPORT | F_DIRECTORY );
        mPickOptions &= ~F_FILE;
    }

    if (filter == FFLOAD_ALL)   // allow application bundles etc. to be traversed; important for DEV-16869, but generally useful
    {
        mPickOptions |= F_NAV_SUPPORT;
    }

    if (blocking) // always true for linux/mac
    {
        // Modal, so pause agent
        send_agent_pause();
    }


    success = doNavChooseDialog(filter);

    if (success)
    {
        if (!getFileCount())
            success = false;
    }

    if (blocking)
    {
        send_agent_resume();
        // Account for the fact that the app has been stalled.
        LLFrameTimer::updateFrameTime();
    }

    return success;
}


bool LLFilePicker::getOpenFileModeless(ELoadFilter filter,
                                       void (*callback)(bool, std::vector<std::string> &, void*),
                                       void *userdata)
{
    if (mLocked)
        return false;

    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    reset();

    mPickOptions &= ~F_MULTIPLE;
    mPickOptions |= F_FILE;

    if (filter == FFLOAD_DIRECTORY) //This should only be called from lldirpicker.
    {

        mPickOptions |= ( F_NAV_SUPPORT | F_DIRECTORY );
        mPickOptions &= ~F_FILE;
    }

    if (filter == FFLOAD_ALL)    // allow application bundles etc. to be traversed; important for DEV-16869, but generally useful
    {
        mPickOptions |= F_NAV_SUPPORT;
    }

    return doNavChooseDialogModeless(filter, callback, userdata);
}

bool LLFilePicker::getMultipleOpenFiles(ELoadFilter filter, bool blocking)
{
    if (mLocked)
        return false;

    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    bool success = false;

    reset();

    mPickOptions |= F_FILE;

    mPickOptions |= F_MULTIPLE;

    if (blocking) // always true for linux/mac
    {
        // Modal, so pause agent
        send_agent_pause();
    }

    success = doNavChooseDialog(filter);

    if (blocking)
    {
        send_agent_resume();
    }

    if (success)
    {
        if (!getFileCount())
            success = false;
        if (getFileCount() > 1)
            mLocked = true;
    }

    // Account for the fact that the app has been stalled.
    LLFrameTimer::updateFrameTime();
    return success;
}


bool LLFilePicker::getMultipleOpenFilesModeless(ELoadFilter filter,
                                                void (*callback)(bool, std::vector<std::string> &, void*),
                                                void *userdata )
{
    if (mLocked)
        return false;

    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    reset();

    mPickOptions |= F_FILE;

    mPickOptions |= F_MULTIPLE;

    return doNavChooseDialogModeless(filter, callback, userdata);
}

bool LLFilePicker::getSaveFile(ESaveFilter filter, const std::string& filename, bool blocking)
{

    if (mLocked)
        return false;

    bool success = false;

    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    reset();

    mPickOptions &= ~F_MULTIPLE;

    if (blocking)
    {
        // Modal, so pause agent
        send_agent_pause();
    }

    success = doNavSaveDialog(filter, filename);

    if (success)
    {
        if (!getFileCount())
            success = false;
    }

    if (blocking)
    {
        send_agent_resume();
    }

    // Account for the fact that the app has been stalled.
    LLFrameTimer::updateFrameTime();
    return success;
}

bool LLFilePicker::getSaveFileModeless(ESaveFilter filter,
                                       const std::string& filename,
                                       void (*callback)(bool, std::string&, void*),
                                       void *userdata)
{
    if (mLocked)
        return false;

    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    reset();

    mPickOptions &= ~F_MULTIPLE;

    return doNavSaveDialogModeless(filter, filename, callback, userdata);
}
//END LL_DARWIN

#elif LL_LINUX

# if LL_GTK

// static
void LLFilePicker::add_to_selectedfiles(gpointer data, gpointer user_data)
{
    // We need to run g_filename_to_utf8 in the user's locale
    std::string saved_locale(setlocale(LC_ALL, NULL));
    setlocale(LC_ALL, "");

    LLFilePicker* picker = (LLFilePicker*) user_data;
    GError *error = NULL;
    gchar* filename_utf8 = g_filename_to_utf8((gchar*)data,
                          -1, NULL, NULL, &error);
    if (error)
    {
        // *FIXME.
        // This condition should really be notified to the user, e.g.
        // through a message box.  Just logging it is inappropriate.

        // g_filename_display_name is ideal, but >= glib 2.6, so:
        // a hand-rolled hacky makeASCII which disallows control chars
        std::string display_name;
        for (const gchar *str = (const gchar *)data; *str; str++)
        {
            display_name += (char)((*str >= 0x20 && *str <= 0x7E) ? *str : '?');
        }
        LL_WARNS() << "g_filename_to_utf8 failed on \"" << display_name << "\": " << error->message << LL_ENDL;
    }

    if (filename_utf8)
    {
        picker->mFiles.push_back(std::string(filename_utf8));
        LL_DEBUGS() << "ADDED FILE " << filename_utf8 << LL_ENDL;
        g_free(filename_utf8);
    }

    setlocale(LC_ALL, saved_locale.c_str());
}

// static
void LLFilePicker::chooser_responder(GtkWidget *widget, gint response, gpointer user_data)
{
    LLFilePicker* picker = (LLFilePicker*)user_data;

    LL_DEBUGS() << "GTK DIALOG RESPONSE " << response << LL_ENDL;

    if (response == GTK_RESPONSE_ACCEPT)
    {
        GSList *file_list = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(widget));
        g_slist_foreach(file_list, (GFunc)add_to_selectedfiles, user_data);
        g_slist_foreach(file_list, (GFunc)g_free, NULL);
        g_slist_free (file_list);
    }

    // let's save the extension of the last added file(considering current filter)
    GtkFileFilter *gfilter = gtk_file_chooser_get_filter(GTK_FILE_CHOOSER(widget));
    if(gfilter)
    {
        std::string filter = gtk_file_filter_get_name(gfilter);

        if(filter == LLTrans::getString("png_image_files"))
        {
            picker->mCurrentExtension = ".png";
        }
        else if(filter == LLTrans::getString("targa_image_files"))
        {
            picker->mCurrentExtension = ".tga";
        }
    }

    // set the default path for this usage context.
    const char* cur_folder = gtk_file_chooser_get_current_folder(GTK_FILE_CHOOSER(widget));
    if (cur_folder != NULL)
    {
        // <FS> FIRE-14924: Remember last used directory
        //picker->mContextToPathMap[picker->mCurContextName] = cur_folder;
        if (picker->mCurContextName == "openfile")
        {
            gSavedSettings.setString("FSFilePickerOpenDirectory", cur_folder);
        }
        else if (picker->mCurContextName == "savefile")
        {
            gSavedSettings.setString("FSFilePickerSaveDirectory", cur_folder);
        }
        // </FS>
    }

    gtk_widget_destroy(widget);
    gtk_main_quit();
}


GtkWindow* LLFilePicker::buildFilePicker(bool is_save, bool is_folder, std::string context)
{
#ifndef LL_MESA_HEADLESS
    if (LLWindowSDL::ll_try_gtk_init())
    {
        GtkWidget *win = NULL;
        GtkFileChooserAction pickertype =
            is_save?
            (is_folder?
             GTK_FILE_CHOOSER_ACTION_CREATE_FOLDER :
             GTK_FILE_CHOOSER_ACTION_SAVE) :
            (is_folder?
             GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER :
             GTK_FILE_CHOOSER_ACTION_OPEN);

        win = gtk_file_chooser_dialog_new(NULL, NULL,
                          pickertype,
                          GTK_STOCK_CANCEL,
                           GTK_RESPONSE_CANCEL,
                          is_folder ?
                          GTK_STOCK_APPLY :
                          (is_save ?
                           GTK_STOCK_SAVE :
                           GTK_STOCK_OPEN),
                           GTK_RESPONSE_ACCEPT,
                          (gchar *)NULL);
        mCurContextName = context;

        // get the default path for this usage context if it's been
        // seen before.
        // <FS> FIRE-14924: Remember last used directory
        //std::map<std::string,std::string>::iterator
        //  this_path = mContextToPathMap.find(context);
        //if (this_path != mContextToPathMap.end())
        //{
        //  gtk_file_chooser_set_current_folder
        //      (GTK_FILE_CHOOSER(win),
        //       this_path->second.c_str());
        //}
        std::string this_path = "";

        if (context == "openfile")
        {
            this_path = gSavedSettings.getString("FSFilePickerOpenDirectory");
        }
        else if (context == "savefile")
        {
            this_path = gSavedSettings.getString("FSFilePickerSaveDirectory");
        }

        if (!this_path.empty())
        {
            gtk_file_chooser_set_current_folder
                (GTK_FILE_CHOOSER(win),
                 this_path.c_str());
        }
        // </FS>

#  if LL_X11
        // Make GTK tell the window manager to associate this
        // dialog with our non-GTK raw X11 window, which should try
        // to keep it on top etc.
        Window XWindowID = LLWindowSDL::get_SDL_XWindowID();
        if (None != XWindowID)
        {
            gtk_widget_realize(GTK_WIDGET(win)); // so we can get its gdkwin
            GdkWindow *gdkwin = gdk_window_foreign_new(XWindowID);
            gdk_window_set_transient_for(GTK_WIDGET(win)->window,
                             gdkwin);
        }
        else
        {
            LL_WARNS() << "Hmm, couldn't get xwid to use for transient." << LL_ENDL;
        }
#  endif //LL_X11

        g_signal_connect (GTK_FILE_CHOOSER(win),
                  "response",
                  G_CALLBACK(LLFilePicker::chooser_responder),
                  this);

        gtk_window_set_modal(GTK_WINDOW(win), TRUE);

        /* GTK 2.6: if (is_folder)
            gtk_file_chooser_set_show_hidden(GTK_FILE_CHOOSER(win),
            TRUE); */

        return GTK_WINDOW(win);
    }
    else
    {
        return NULL;
    }
#else
    return NULL;
#endif //LL_MESA_HEADLESS
}

static void add_common_filters_to_gtkchooser(GtkFileFilter *gfilter,
                         GtkWindow *picker,
                         std::string filtername)
{
    gtk_file_filter_set_name(gfilter, filtername.c_str());
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(picker),
                    gfilter);
    GtkFileFilter *allfilter = gtk_file_filter_new();
    gtk_file_filter_add_pattern(allfilter, "*");
    gtk_file_filter_set_name(allfilter, LLTrans::getString("all_files").c_str());
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(picker), allfilter);
    gtk_file_chooser_set_filter(GTK_FILE_CHOOSER(picker), gfilter);
}

static std::string add_simple_pattern_filter_to_gtkchooser(GtkWindow *picker,
                               std::string pattern,
                               std::string filtername)
{
    GtkFileFilter *gfilter = gtk_file_filter_new();
    gtk_file_filter_add_pattern(gfilter, pattern.c_str());
    add_common_filters_to_gtkchooser(gfilter, picker, filtername);
    return filtername;
}

static std::string add_simple_mime_filter_to_gtkchooser(GtkWindow *picker,
                            std::string mime,
                            std::string filtername)
{
    GtkFileFilter *gfilter = gtk_file_filter_new();
    gtk_file_filter_add_mime_type(gfilter, mime.c_str());
    add_common_filters_to_gtkchooser(gfilter, picker, filtername);
    return filtername;
}

static std::string add_wav_filter_to_gtkchooser(GtkWindow *picker)
{
    return add_simple_mime_filter_to_gtkchooser(picker,  "audio/x-wav",
                            LLTrans::getString("sound_files") + " (*.wav)");
}

static std::string add_anim_filter_to_gtkchooser(GtkWindow *picker)
{
    GtkFileFilter *gfilter = gtk_file_filter_new();
    gtk_file_filter_add_pattern(gfilter, "*.bvh");
    gtk_file_filter_add_pattern(gfilter, "*.anim");
    std::string filtername = LLTrans::getString("animation_files") + " (*.bvh; *.anim)";
    add_common_filters_to_gtkchooser(gfilter, picker, filtername);
    return filtername;
}

static std::string add_xml_filter_to_gtkchooser(GtkWindow *picker)
{
    return add_simple_pattern_filter_to_gtkchooser(picker,  "*.xml",
                                                   LLTrans::getString("xml_file") + " (*.xml)");
}

static std::string add_collada_filter_to_gtkchooser(GtkWindow *picker)
{
    return add_simple_pattern_filter_to_gtkchooser(picker,  "*.dae",
                               LLTrans::getString("collada_files") + " (*.dae)");
}

// <FS:Beq> migrate to GLTF support
static std::string add_model_filter_to_gtkchooser(GtkWindow *picker)
{
// "Model files (*.dae, *.gltf, *.glb)"
    GtkFileFilter *gfilter = gtk_file_filter_new();
    gtk_file_filter_add_pattern(gfilter, "*.dae");
    gtk_file_filter_add_pattern(gfilter, "*.gltf");
    gtk_file_filter_add_pattern(gfilter, "*.glb");
    std::string filtername = LLTrans::getString("model_files") + " (*.dae; *.gltf; *.glb)";
    add_common_filters_to_gtkchooser(gfilter, picker, filtername);
    return filtername;
}
// </FS:Beq>

static std::string add_imageload_filter_to_gtkchooser(GtkWindow *picker)
{
    GtkFileFilter *gfilter = gtk_file_filter_new();
    gtk_file_filter_add_pattern(gfilter, "*.tga");
    gtk_file_filter_add_mime_type(gfilter, HTTP_CONTENT_IMAGE_JPEG.c_str());
    gtk_file_filter_add_mime_type(gfilter, HTTP_CONTENT_IMAGE_PNG.c_str());
    gtk_file_filter_add_mime_type(gfilter, HTTP_CONTENT_IMAGE_BMP.c_str());
    std::string filtername = LLTrans::getString("image_files") + " (*.tga; *.bmp; *.jpg; *.png)";
    add_common_filters_to_gtkchooser(gfilter, picker, filtername);
    return filtername;
}

static std::string add_script_filter_to_gtkchooser(GtkWindow *picker)
{
    return add_simple_mime_filter_to_gtkchooser(picker,  HTTP_CONTENT_TEXT_PLAIN,
                            LLTrans::getString("script_files") + " (*.lsl)");
}

static std::string add_dictionary_filter_to_gtkchooser(GtkWindow *picker)
{
    return add_simple_mime_filter_to_gtkchooser(picker, HTTP_CONTENT_TEXT_PLAIN,
                            LLTrans::getString("dictionary_files") + " (*.dic; *.xcu)");
}

// <FS:CR> GTK Import/Export filters
static std::string add_import_filter_to_gtkchooser(GtkWindow *picker)
{
    GtkFileFilter *gfilter = gtk_file_filter_new();
    gtk_file_filter_add_pattern(gfilter, "*.oxp");
    std::string filtername = LLTrans::getString("backup_files") + " (*.oxp)";
    //gtk_file_filter_add_pattern(gfilter, "*.hpa");
    //std::string filtername = LLTrans::getString("backup_files") + " (*.oxp; *.hpa)";
    add_common_filters_to_gtkchooser(gfilter, picker, filtername);
    return filtername;
}
// </FS:CR>

static std::string add_save_texture_filter_to_gtkchooser(GtkWindow *picker)
{
    GtkFileFilter *gfilter_tga = gtk_file_filter_new();
    GtkFileFilter *gfilter_png = gtk_file_filter_new();

    gtk_file_filter_add_pattern(gfilter_tga, "*.tga");
    gtk_file_filter_add_mime_type(gfilter_png, "image/png");
    std::string caption = LLTrans::getString("save_texture_image_files") + " (*.tga; *.png)";
    gtk_file_filter_set_name(gfilter_tga, LLTrans::getString("targa_image_files").c_str());
    gtk_file_filter_set_name(gfilter_png, LLTrans::getString("png_image_files").c_str());

    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(picker),
                    gfilter_png);
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(picker),
                    gfilter_tga);
    return caption;
}

bool LLFilePicker::getSaveFile( ESaveFilter filter, const std::string& filename, bool blocking )
{
    bool rtn = false;

    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    gViewerWindow->getWindow()->beforeDialog();

    reset();

    GtkWindow* picker = buildFilePicker(true, false, "savefile");

    if (picker)
    {
        std::string suggest_name = "untitled";
        std::string suggest_ext = "";
        std::string caption = LLTrans::getString("save_file_verb") + " ";
        switch (filter)
        {
        case FFSAVE_WAV:
            caption += add_wav_filter_to_gtkchooser(picker);
            suggest_ext = ".wav";
            break;
        case FFSAVE_TGA:
            caption += add_simple_pattern_filter_to_gtkchooser
                (picker, "*.tga", LLTrans::getString("targa_image_files") + " (*.tga)");
            suggest_ext = ".tga";
            break;
        case FFSAVE_BMP:
            caption += add_simple_mime_filter_to_gtkchooser
                (picker, HTTP_CONTENT_IMAGE_BMP, LLTrans::getString("bitmap_image_files") + " (*.bmp)");
            suggest_ext = ".bmp";
            break;
        case FFSAVE_PNG:
            caption += add_simple_mime_filter_to_gtkchooser
                (picker, "image/png", LLTrans::getString("png_image_files") + " (*.png)");
            suggest_ext = ".png";
            break;
        case FFSAVE_TGAPNG:
            caption += add_save_texture_filter_to_gtkchooser(picker);
            suggest_ext = ".png";
            break;
        case FFSAVE_AVI:
            caption += add_simple_mime_filter_to_gtkchooser
                (picker, "video/x-msvideo",
                 LLTrans::getString("avi_movie_file") + " (*.avi)");
            suggest_ext = ".avi";
            break;
        case FFSAVE_ANIM:
            caption += add_simple_pattern_filter_to_gtkchooser
                (picker, "*.xaf", LLTrans::getString("xaf_animation_file") + " (*.xaf)");
            suggest_ext = ".xaf";
            break;
        case FFSAVE_XML:
            caption += add_simple_pattern_filter_to_gtkchooser
                (picker, "*.xml", LLTrans::getString("xml_file") + " (*.xml)");
            suggest_ext = ".xml";
            break;
        case FFSAVE_RAW:
            caption += add_simple_pattern_filter_to_gtkchooser
                (picker, "*.raw", LLTrans::getString("raw_file") + " (*.raw)");
            suggest_ext = ".raw";
            break;
        case FFSAVE_J2C:
            // *TODO: Should this be 'image/j2c' ?
            caption += add_simple_mime_filter_to_gtkchooser
                (picker, "images/jp2",
                 LLTrans::getString("compressed_image_files") + " (*.j2c)");
            suggest_ext = ".j2c";
            break;
        case FFSAVE_SCRIPT:
            caption += add_script_filter_to_gtkchooser(picker);
            suggest_ext = ".lsl";
            break;
// <FS:CR> Export filter
        case FFSAVE_EXPORT:
            caption += add_simple_pattern_filter_to_gtkchooser
                (picker, "*.oxp", LLTrans::getString("backup_files") + " (*.oxp)");
            break;
        case FFSAVE_COLLADA:
            caption += add_simple_pattern_filter_to_gtkchooser
                (picker, "*.dae", LLTrans::getString("collada_files") + " (*.dae)");
            break;
        // [FS:CR] FIRE-12276
        case FFSAVE_CSV:
            caption += add_simple_pattern_filter_to_gtkchooser
                (picker, "*.csv", LLTrans::getString("csv_files") + " (*.csv)");
// </FS:CR>
        default:;
            break;
        }

        gtk_window_set_title(GTK_WINDOW(picker), caption.c_str());

        if (filename.empty())
        {
            suggest_name += suggest_ext;

            gtk_file_chooser_set_current_name
                (GTK_FILE_CHOOSER(picker),
                 suggest_name.c_str());
        }
        else
        {
            gtk_file_chooser_set_current_name
                (GTK_FILE_CHOOSER(picker), filename.c_str());
        }

        gtk_widget_show_all(GTK_WIDGET(picker));

        gtk_main();

        rtn = (getFileCount() == 1);

        if(rtn && filter == FFSAVE_TGAPNG)
        {
            std::string selected_file = mFiles.back();
            mFiles.pop_back();
            mFiles.push_back(selected_file + mCurrentExtension);
        }
    }

    gViewerWindow->getWindow()->afterDialog();

    return rtn;
}

bool LLFilePicker::getOpenFile( ELoadFilter filter, bool blocking )
{
    bool rtn = false;

    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    gViewerWindow->getWindow()->beforeDialog();

    reset();

    GtkWindow* picker = buildFilePicker(false, false, "openfile");

    if (picker)
    {
        std::string caption = LLTrans::getString("load_file_verb") + " ";
        std::string filtername = "";
        switch (filter)
        {
        case FFLOAD_WAV:
            filtername = add_wav_filter_to_gtkchooser(picker);
            break;
        case FFLOAD_ANIM:
            filtername = add_anim_filter_to_gtkchooser(picker);
            break;
        case FFLOAD_XML:
            filtername = add_xml_filter_to_gtkchooser(picker);
            break;
        case FFLOAD_GLTF:
            filtername = dead_code_should_blow_up_here(picker);
            break;
        case FFLOAD_COLLADA:
            filtername = add_model_filter_to_gtkchooser(picker);
            break;
        case FFLOAD_IMAGE:
            filtername = add_imageload_filter_to_gtkchooser(picker);
            break;
        case FFLOAD_SCRIPT:
            filtername = add_script_filter_to_gtkchooser(picker);
            break;
        case FFLOAD_DICTIONARY:
            filtername = add_dictionary_filter_to_gtkchooser(picker);
            break;
// <FS:CR> Import filter
        case FFLOAD_IMPORT:
            filtername = add_import_filter_to_gtkchooser(picker);
            break;
// </FS:CR>
        default:;
            break;
        }

        caption += filtername;

        gtk_window_set_title(GTK_WINDOW(picker), caption.c_str());

        gtk_widget_show_all(GTK_WIDGET(picker));
        gtk_main();

        rtn = (getFileCount() == 1);
    }

    gViewerWindow->getWindow()->afterDialog();

    return rtn;
}

bool LLFilePicker::getMultipleOpenFiles( ELoadFilter filter, bool blocking)
{
    bool rtn = false;

    // if local file browsing is turned off, return without opening dialog
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    gViewerWindow->getWindow()->beforeDialog();

    reset();

    GtkWindow* picker = buildFilePicker(false, false, "openfile");

    if (picker)
    {
        gtk_file_chooser_set_select_multiple (GTK_FILE_CHOOSER(picker),
                              TRUE);

        gtk_window_set_title(GTK_WINDOW(picker), LLTrans::getString("load_files").c_str());

        gtk_widget_show_all(GTK_WIDGET(picker));
        gtk_main();
        rtn = !mFiles.empty();
    }

    gViewerWindow->getWindow()->afterDialog();

    return rtn;
}

#elif LL_FLTK

// <Rekindled> FIRE-36898: on current distributions (gdk-pixbuf 2.44 and later) the
// GTK file chooser that FLTK opens inside the viewer process hangs in the glycin image
// loader sandbox (bwrap) and then aborts, so Ctrl+U and Build > Upload were dead. Ask
// a separate program (kdialog or zenity) to show the dialog instead: it runs in a clean
// process with the original environment, and a hang or crash there cannot take the
// viewer with it. If neither program is installed or it fails to run, the FLTK chooser
// below is used as before.
#include <dlfcn.h>
#include <spawn.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include "llthread.h"   // on_main_thread()

extern char** environ;

namespace
{
    std::string rk_trim(const std::string& s)
    {
        size_t b = s.find_first_not_of(" \t\r\n");
        if (b == std::string::npos)
        {
            return std::string();
        }
        size_t e = s.find_last_not_of(" \t\r\n");
        return s.substr(b, e - b + 1);
    }

    // "*.{tga,png}" -> "*.tga *.png"
    std::string rk_expand_braces(const std::string& pat)
    {
        size_t open = pat.find('{');
        size_t close = (open == std::string::npos) ? std::string::npos : pat.find('}', open);
        if (open == std::string::npos || close == std::string::npos)
        {
            return pat;
        }
        std::string pre = pat.substr(0, open);
        std::string post = pat.substr(close + 1);
        std::string inner = pat.substr(open + 1, close - open - 1);
        std::string result;
        size_t s = 0;
        while (s <= inner.size())
        {
            size_t e = inner.find(',', s);
            if (e == std::string::npos)
            {
                e = inner.size();
            }
            if (!result.empty())
            {
                result += ' ';
            }
            result += pre + inner.substr(s, e - s) + post;
            s = e + 1;
        }
        return result;
    }

    std::string rk_find_in_path(const char* name)
    {
        const char* path = getenv("PATH");
        std::string p(path ? path : "/usr/local/bin:/usr/bin:/bin");
        size_t start = 0;
        while (start <= p.size())
        {
            size_t end = p.find(':', start);
            if (end == std::string::npos)
            {
                end = p.size();
            }
            if (end > start)
            {
                std::string full = p.substr(start, end - start) + "/" + name;
                if (access(full.c_str(), X_OK) == 0)
                {
                    return full;
                }
            }
            start = end + 1;
        }
        return std::string();
    }

    // The environment for the helper: what the user had before the launcher script put the
    // viewer's own lib folder in front of the library path, without the libraries that the
    // launcher preloads for the viewer.
    std::vector<std::string> rk_helper_environment()
    {
        std::vector<std::string> env;
        const char* saved = getenv("SAVED_LD_LIBRARY_PATH");
        for (char** e = environ; e && *e; ++e)
        {
            std::string entry(*e);
            if (entry.compare(0, 16, "LD_LIBRARY_PATH=") == 0 && saved)
            {
                continue;
            }
            if (entry.compare(0, 11, "LD_PRELOAD=") == 0)
            {
                std::string kept;
                std::string list = entry.substr(11);
                size_t s = 0;
                while (s <= list.size())
                {
                    size_t n = list.find_first_of(": ", s);
                    if (n == std::string::npos)
                    {
                        n = list.size();
                    }
                    std::string item = list.substr(s, n - s);
                    size_t slash = item.rfind('/');
                    std::string base = (slash == std::string::npos) ? item : item.substr(slash + 1);
                    if (!item.empty()
                        && base.compare(0, 11, "libjemalloc") != 0
                        && base.compare(0, 6, "libssl") != 0
                        && base.compare(0, 9, "libcrypto") != 0)
                    {
                        kept += (kept.empty() ? "" : ":") + item;
                    }
                    s = n + 1;
                }
                if (kept.empty())
                {
                    continue;
                }
                entry = "LD_PRELOAD=" + kept;
            }
            env.push_back(entry);
        }
        if (saved && *saved)
        {
            env.push_back(std::string("LD_LIBRARY_PATH=") + saved);
        }
        return env;
    }

    // Runs the program and collects what it prints. Returns 0 when it exited with 0,
    // 1 when it exited with 1 (the dialog was cancelled), -1 when it could not be run or failed.
    int rk_run_helper(const std::vector<std::string>& args, std::string& output)
    {
        output.clear();
        int fds[2];
        if (pipe2(fds, O_CLOEXEC) != 0)
        {
            return -1;
        }

        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_adddup2(&actions, fds[1], 1);
        posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);

        posix_spawnattr_t attr;
        posix_spawnattr_init(&attr);
        sigset_t none;
        sigemptyset(&none);
        posix_spawnattr_setsigmask(&attr, &none);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK);

        std::vector<char*> argv;
        for (const std::string& a : args)
        {
            argv.push_back(const_cast<char*>(a.c_str()));
        }
        argv.push_back(nullptr);

        std::vector<std::string> env = rk_helper_environment();
        std::vector<char*> envp;
        for (const std::string& e : env)
        {
            envp.push_back(const_cast<char*>(e.c_str()));
        }
        envp.push_back(nullptr);

        pid_t pid = 0;
        int rc = posix_spawn(&pid, args[0].c_str(), &actions, &attr, argv.data(), envp.data());
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attr);
        close(fds[1]);
        if (rc != 0)
        {
            close(fds[0]);
            LL_WARNS() << "File dialog helper " << args[0] << " did not start, error " << rc << LL_ENDL;
            return -1;
        }

        char buf[4096];
        for (;;)
        {
            ssize_t n = read(fds[0], buf, sizeof(buf));
            if (n > 0)
            {
                output.append(buf, (size_t)n);
            }
            else if (n < 0 && errno == EINTR)
            {
                continue;
            }
            else
            {
                break;
            }
        }
        close(fds[0]);

        int status = 0;
        pid_t w;
        while ((w = waitpid(pid, &status, 0)) < 0 && errno == EINTR)
        {
        }
        if (w < 0)
        {
            // somebody else collected the exit status: go by what was printed
            return output.empty() ? 1 : 0;
        }
        if (WIFEXITED(status))
        {
            int code = WEXITSTATUS(status);
            if (code == 0)
            {
                return 0;
            }
            if (code == 1)
            {
                return 1;
            }
            LL_WARNS() << "File dialog helper " << args[0] << " exited with " << code << LL_ENDL;
            return -1;
        }
        LL_WARNS() << "File dialog helper " << args[0] << " ended by a signal" << LL_ENDL;
        return -1;
    }

    // Shows the dialog with kdialog or zenity. Returns 0 with the chosen files, 1 when the
    // user cancelled, -1 when no helper is usable (the caller then uses the FLTK chooser).
    int rk_pick_with_helper(bool save, bool multiple, bool folder, const std::string& title,
                            const std::string& filter, std::vector<std::string>& files)
    {
        // the filter is "description \tpatterns" or just "patterns"
        std::string desc;
        std::string pats;
        size_t tab = filter.find('\t');
        if (tab == std::string::npos)
        {
            pats = rk_trim(filter);
        }
        else
        {
            desc = rk_trim(filter.substr(0, tab));
            pats = rk_trim(filter.substr(tab + 1));
        }
        pats = rk_expand_braces(pats);
        if (desc.empty())
        {
            desc = pats;
        }
        for (char& c : desc)
        {
            if (c == '|')
            {
                c = '/';
            }
        }
        const std::string all_files = LLTrans::getString("all_files");

        std::string zenity = rk_find_in_path("zenity");
        std::string kdialog = rk_find_in_path("kdialog");
        const char* desktop = getenv("XDG_CURRENT_DESKTOP");
        bool kde_first = desktop && strstr(desktop, "KDE");

        std::vector<std::string> order;
        if (kde_first)
        {
            order = { "kdialog", "zenity" };
        }
        else
        {
            order = { "zenity", "kdialog" };
        }

        for (const std::string& which : order)
        {
            std::vector<std::string> args;
            if (which == "kdialog")
            {
                if (kdialog.empty())
                {
                    continue;
                }
                args.push_back(kdialog);
                args.push_back("--title");
                args.push_back(title);
                if (multiple)
                {
                    args.push_back("--multiple");
                    args.push_back("--separate-output");
                }
                args.push_back(folder ? "--getexistingdirectory" : (save ? "--getsavefilename" : "--getopenfilename"));
                const char* home = getenv("HOME");
                args.push_back(home && *home ? home : "/");
                if (!folder)
                {
                    std::string kfilter;
                    if (!pats.empty())
                    {
                        kfilter = pats + "|" + desc + "\n";
                    }
                    kfilter += "*|" + all_files;
                    args.push_back(kfilter);
                }
            }
            else
            {
                if (zenity.empty())
                {
                    continue;
                }
                args.push_back(zenity);
                args.push_back("--file-selection");
                args.push_back("--title=" + title);
                if (folder)
                {
                    args.push_back("--directory");
                }
                if (save)
                {
                    args.push_back("--save");
                    args.push_back("--confirm-overwrite");
                }
                if (multiple)
                {
                    args.push_back("--multiple");
                    args.push_back("--separator=\n");
                }
                if (!folder)
                {
                    if (!pats.empty())
                    {
                        args.push_back("--file-filter=" + desc + " | " + pats);
                    }
                    args.push_back("--file-filter=" + all_files + " | *");
                }
            }

            std::string output;
            LL_INFOS() << "File dialog: asking " << args[0] << " to show it" << LL_ENDL;
            int res = rk_run_helper(args, output);
            if (res == 0)
            {
                size_t s = 0;
                while (s < output.size())
                {
                    size_t e = output.find('\n', s);
                    if (e == std::string::npos)
                    {
                        e = output.size();
                    }
                    std::string line = output.substr(s, e - s);
                    if (!line.empty() && line.back() == '\r')
                    {
                        line.pop_back();
                    }
                    if (!line.empty())
                    {
                        files.push_back(line);
                    }
                    s = e + 1;
                }
                return 0;
            }
            if (res == 1)
            {
                return 1;
            }
            // this helper failed: try the next one
        }
        return -1;
    }
}

// true when kdialog or zenity is installed: the dialog then does not need the main thread,
// so the viewer can keep running while it is open
bool LLFilePicker::canUseExternalDialog()
{
    static const bool found = !rk_find_in_path("zenity").empty() || !rk_find_in_path("kdialog").empty();
    return found;
}

// the folder dialog (LLDirPicker) uses the same programs: 0 with the folder in "folder",
// 1 when cancelled, -1 when no program worked
int LLFilePicker::pickFolderWithHelper(const std::string& title, std::string& folder)
{
    std::vector<std::string> picked;
    int res = rk_pick_with_helper(false, false, true, title, std::string(), picked);
    if (res == 0)
    {
        if (picked.empty())
        {
            return 1;
        }
        folder = picked[0];
    }
    return res;
}
// </Rekindled>

bool LLFilePicker::getOpenFileModeless(ELoadFilter filter,
                                       void (*callback)(bool, std::vector<std::string> &, void*),
                                       void *userdata)
{
    // not supposed to be used yet, use LLFilePickerThread
    LL_ERRS() << "NOT IMPLEMENTED" << LL_ENDL;
    return false;
}


bool LLFilePicker::getMultipleOpenFilesModeless(ELoadFilter filter,
                                                void (*callback)(bool, std::vector<std::string> &, void*),
                                                void *userdata )
{
    // not supposed to be used yet, use LLFilePickerThread
    LL_ERRS() << "NOT IMPLEMENTED" << LL_ENDL;
    return false;
}

bool LLFilePicker::getSaveFileModeless(ESaveFilter filter,
                                       const std::string& filename,
                                       void (*callback)(bool, std::string&, void*),
                                       void *userdata)
{
    // not supposed to be used yet, use LLFilePickerThread
    LL_ERRS() << "NOT IMPLEMENTED" << LL_ENDL;
    return false;
}

bool LLFilePicker::getSaveFile( ESaveFilter filter, const std::string& filename, bool blocking )
{
    return openFileDialog( filter, blocking, eSaveFile );
}

bool LLFilePicker::getOpenFile( ELoadFilter filter, bool blocking )
{
    return openFileDialog( filter, blocking, eOpenFile );
}

bool LLFilePicker::getMultipleOpenFiles( ELoadFilter filter, bool blocking)
{
    return openFileDialog( filter, blocking, eOpenMultiple );
}

bool LLFilePicker::openFileDialog( int32_t filter, bool blocking, EType aType )
{
    if ( check_local_file_access_enabled() == false )
        return false;

    reset();
    Fl_Native_File_Chooser::Type flType = Fl_Native_File_Chooser::BROWSE_FILE;

    if( aType == eOpenMultiple )
        flType = Fl_Native_File_Chooser::BROWSE_MULTI_FILE;
    else if( aType == eSaveFile )
        flType = Fl_Native_File_Chooser::BROWSE_SAVE_FILE;

    std::string file_dialog_title;
    std::string file_dialog_filter;

    if (aType == EType::eSaveFile)
    {
        std::string file_type("all_files");

        switch ((ESaveFilter) filter)
        {
            case FFSAVE_ALL:
                break;
            case FFSAVE_TGA:
                file_type = "targa_image_files";
                file_dialog_filter = "*.tga";
                break;
            case FFSAVE_BMP:
                file_type = "bitmap_image_files";
                file_dialog_filter = "*.bmp";
                break;
            case FFSAVE_AVI:
                file_type = "avi_movie_file";
                file_dialog_filter = "*.avi";
                break;
            case FFSAVE_ANIM:
                file_type = "xaf_animation_file";
                file_dialog_filter = "*.xaf";
                break;
            case FFSAVE_XML:
                file_type = "xml_file";
                file_dialog_filter = "*.xml";
                break;
            case FFSAVE_COLLADA:
                file_type = "collada_files";
                file_dialog_filter = "*.dae";
                break;
            case FFSAVE_RAW:
                file_type = "raw_file";
                file_dialog_filter = "*.raw";
                break;
            case FFSAVE_J2C:
                file_type = "compressed_image_files";
                file_dialog_filter = "*.j2c";
                break;
            case FFSAVE_PNG:
                file_type = "png_image_files";
                file_dialog_filter = "*.png";
                break;
            case FFSAVE_JPEG:
                file_type = "jpeg_image_files";
                file_dialog_filter = "*.{jpg,jpeg}";
                break;
            case FFSAVE_SCRIPT:
                file_type = "script_files";
                file_dialog_filter = "*.lsl";
                break;
            case FFSAVE_TGAPNG:
                file_type = "save_texture_image_files";
                file_dialog_filter = "*.{tga,png}";
                break;
            case FFSAVE_WAV:
                file_type = "sound_files";
                file_dialog_filter = "*.wav";
                break;

            // <FS:Zi> Handle all enums in a switch, or you make GCC unhappy
            case FFSAVE_GLTF:
                file_type = "gltf_files";
                file_dialog_filter = "*.{gltf,glb}";
                break;
            // </FS:Zi>

            // Firestorm additions
            case FFSAVE_BEAM:
                file_type = "xml_file";
                file_dialog_filter = "*.xml";
                break;
            case FFSAVE_EXPORT:
                file_type = "backup_files";
                file_dialog_filter = "*.oxp";
                break;
            case FFSAVE_CSV:
                file_type = "csv_files";
                file_dialog_filter = "*.csv";
                break;

#ifdef _CORY_TESTING
            case FFSAVE_GEOMETRY:
                // no file type translation for this, so using the default "all_files" for now
                file_dialog_filter = "*.slg";
                break;
#endif
        }

        // can't say I like this combining of verb+type, it might not work too well in all languages -Zi
        file_dialog_title = LLTrans::getString("save_file_verb") + " " + LLTrans::getString(file_type);
        file_dialog_filter = LLTrans::getString(file_type) + " \t" + file_dialog_filter;
    }
    else
    {
        std::string file_type("all_files");

        switch ((ELoadFilter) filter)
        {
            case FFLOAD_ALL:
                break;
            case FFLOAD_WAV:
                file_type = "sound_files";
                file_dialog_filter = "*.wav";
                break;
            case FFLOAD_IMAGE:
                file_type = "image_files";
                file_dialog_filter = "*.{tga,bmp,jpg,jpeg,png}";
                break;
            case FFLOAD_ANIM:
                file_type = "animation_files";
                file_dialog_filter = "*.{bvh,anim}";
                break;
            case FFLOAD_XML:
                file_type = "xml_file";
                file_dialog_filter = "*.xml";
                break;
            case FFLOAD_SLOBJECT:
                file_type = "xml_file";
                file_dialog_filter = "*.slobject";
                break;
            case FFLOAD_RAW:
                file_type = "raw_file";
                file_dialog_filter = "*.raw";
                break;
            case FFLOAD_MODEL:
                file_type = "model_files";
                file_dialog_filter = "*.{dae,gltf,glb}";
                break;
            case FFLOAD_COLLADA:
                file_type = "collada_files";
                file_dialog_filter = "*.dae";
                break;
            case FFLOAD_SCRIPT:
                file_type = "script_files";
                file_dialog_filter = "*.lsl";
                break;
            case FFLOAD_DICTIONARY:
                file_type = "dictionary_files";
                file_dialog_filter = "*.{dic,xcu}";
                break;
            case FFLOAD_DIRECTORY:
                file_type = "choose_the_directory";
                break;
            case FFLOAD_EXE:
                file_type = "executable_files";
                break;

            // <FS:Zi> Handle all enums in a switch, or you make GCC unhappy
            case FFLOAD_GLTF:
                file_type = "gltf_files";
                file_dialog_filter = "*.{gltf,glb}";
                break;
            case FFLOAD_MATERIAL:
                file_type = "material_files";
                file_dialog_filter = "*.{gltf,glb}";
                break;
            case FFLOAD_HDRI:
                file_type = "hdri_files";
                file_dialog_filter = "*.{exr}";
                break;
            case FFLOAD_MATERIAL_TEXTURE:
                file_type = "material_texture_files";
                file_dialog_filter = "*.{gltf,glb,tga,bmp,jpg,jpeg,png}";
                break;
            // </FS:Zi>

            // Firestorm additions
            case FFLOAD_IMPORT:
                file_type = "backup_files";
                file_dialog_filter = "*.oxp";
                break;

#ifdef _CORY_TESTING
            case FFLOAD_GEOMETRY:
                // no file type translation for this, so using the default "all_files" for now
                file_dialog_filter = "*.slg";
                break;
#endif
        }

        if (aType == EType::eOpenMultiple)
        {
            file_dialog_title = LLTrans::getString("load_files");
        }
        else
        {
            // can't say I like this combining of verb+type, it might not work too well in all languages -Zi
            file_dialog_title = LLTrans::getString("load_file_verb") + " " + LLTrans::getString(file_type);
            file_dialog_filter = LLTrans::getString(file_type) + " \t" + file_dialog_filter;
        }
    }

    // <Rekindled> FIRE-36898: show the dialog in a separate program first (see above)
    // The window is only touched on the main thread: when the picker thread runs this, the
    // viewer keeps running while the dialog is open and the window is left alone.
    const bool on_main = on_main_thread();
    {
        std::vector<std::string> picked;
        if (on_main)
        {
            gViewerWindow->getWindow()->beforeDialog();
        }
        int helper = rk_pick_with_helper(aType == eSaveFile, aType == eOpenMultiple, false,
                                         file_dialog_title, file_dialog_filter, picked);
        if (on_main)
        {
            gViewerWindow->getWindow()->afterDialog();
        }
        if (helper >= 0)
        {
            if (helper == 0)
            {
                mFiles = picked;
            }
            return mFiles.empty() ? false : true;
        }
    }
    if (!on_main)
    {
        // FLTK and GTK are not made to run off the main thread
        LL_WARNS() << "No file dialog program worked and the FLTK chooser cannot run on this thread" << LL_ENDL;
        return false;
    }
    // </Rekindled>

    gViewerWindow->getWindow()->beforeDialog();

    bool minimized = false;
    {
        // Not made before this point, so the GTK libraries are only loaded when it is used.
        Fl_Native_File_Chooser flDlg;

        flDlg.title(file_dialog_title.c_str());
        flDlg.type(flType);

        if (!file_dialog_filter.empty())
        {
            flDlg.filter(file_dialog_filter.c_str());
        }

        // <RK> When FLTK found GTK 2 it shows the GTK chooser, and that window opens behind the viewer window from the second time on (the desktop does not hand focus to a window from a
        // process whose own last click is old); with the viewer not drawing, that looks like a hang. Take the viewer window out of the way while the dialog is open.
        // FLTK's own dialog (no usable GTK) does not have the problem and is left alone.
        void* gtk2 = dlopen("libgtk-x11-2.0.so.0", RTLD_LAZY | RTLD_NOLOAD);
        if (gtk2)
        {
            dlclose(gtk2);
            LL_INFOS() << "File dialog: the GTK chooser is used, the viewer window is minimized while it is open" << LL_ENDL;
            gViewerWindow->getWindow()->minimize();
            minimized = true;
        }

        int res = flDlg.show();
        gViewerWindow->getWindow()->afterDialog();

        if( res == 0 )
        {
            int32_t count = flDlg.count();
            if( count < 0 )
                count = 0;
            for( int32_t i = 0; i < count; ++i )
            {
                char const *pFile = flDlg.filename(i);
                if( pFile && strlen(pFile) > 0 )
                    mFiles.push_back( pFile  );
            }
        }
        else if( res == -1 )
        {
            LL_WARNS() << "FLTK failed: " <<  flDlg.errmsg() << LL_ENDL;
        }
    }

    // <Rekindled> FLTK's own dialog (used when GTK cannot be loaded) closes its window when the chooser is destroyed above, but FLTK talks to the display over a connection of its own that nothing
    // in the viewer services afterwards: the close request sat unsent and the window stayed on screen, frozen, with the OK button drawn pressed. Send it now.
    Fl::flush();
    Fl::check();
    if (minimized)
    {
        gViewerWindow->getWindow()->restore();
    }
    // </Rekindled>

    return mFiles.empty() ? false : true;
}

# else // LL_GTK

// Hacky stubs designed to facilitate fake getSaveFile and getOpenFile with
// static results, when we don't have a real filepicker.

bool LLFilePicker::getSaveFile( ESaveFilter filter, const std::string& filename, bool blocking )
{
    // if local file browsing is turned off, return without opening dialog
    // (Even though this is a stub, I think we still should not return anything at all)
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    reset();

    LL_INFOS() << "getSaveFile suggested filename is [" << filename
        << "]" << LL_ENDL;
    if (!filename.empty())
    {
        mFiles.push_back(gDirUtilp->getLindenUserDir() + gDirUtilp->getDirDelimiter() + filename);
        return true;
    }
    return false;
}

bool LLFilePicker::getSaveFileModeless(ESaveFilter filter,
                                       const std::string& filename,
                                       void (*callback)(bool, std::string&, void*),
                                       void *userdata)
{
    LL_ERRS() << "NOT IMPLEMENTED" << LL_ENDL;
    return false;
}

bool LLFilePicker::getOpenFile( ELoadFilter filter, bool blocking )
{
    // if local file browsing is turned off, return without opening dialog
    // (Even though this is a stub, I think we still should not return anything at all)
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    reset();

    // HACK: Static filenames for 'open' until we implement filepicker
    std::string filename = gDirUtilp->getLindenUserDir() + gDirUtilp->getDirDelimiter() + "upload";
    switch (filter)
    {
    case FFLOAD_WAV: filename += ".wav"; break;
    case FFLOAD_IMAGE: filename += ".tga"; break;
    case FFLOAD_ANIM: filename += ".bvh"; break;
    default: break;
    }
    mFiles.push_back(filename);
    LL_INFOS() << "getOpenFile: Will try to open file: " << filename << LL_ENDL;
    return true;
}

bool LLFilePicker::getOpenFileModeless(ELoadFilter filter,
                                       void (*callback)(bool, std::vector<std::string> &, void*),
                                       void *userdata)
{
    LL_ERRS() << "NOT IMPLEMENTED" << LL_ENDL;
    return false;
}

bool LLFilePicker::getMultipleOpenFiles( ELoadFilter filter, bool blocking)
{
    // if local file browsing is turned off, return without opening dialog
    // (Even though this is a stub, I think we still should not return anything at all)
    if (!check_local_file_access_enabled())
    {
        return false;
    }

    reset();
    return false;
}

bool LLFilePicker::getMultipleOpenFilesModeless(ELoadFilter filter,
                                                void (*callback)(bool, std::vector<std::string> &, void*),
                                                void *userdata )
{
    LL_ERRS() << "NOT IMPLEMENTED" << LL_ENDL;
    return false;
}

#endif // LL_GTK

#else // not implemented

bool LLFilePicker::getSaveFile( ESaveFilter filter, const std::string& filename, bool blocking )
{
    reset();
    return false;
}

bool LLFilePicker::getOpenFile( ELoadFilter filter )
{
    reset();
    return false;
}

bool LLFilePicker::getMultipleOpenFiles( ELoadFilter filter, bool blocking)
{
    reset();
    return false;
}

#endif // LL_LINUX

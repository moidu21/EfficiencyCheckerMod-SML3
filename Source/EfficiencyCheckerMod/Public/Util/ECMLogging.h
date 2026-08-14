#pragma once

#include "CoreMinimal.h"
#include "Logging/LogMacros.h"
#include "Util/EfficiencyCheckerConfiguration.h"

#include <sstream>

#define FUNCTIONSTR2(x) #x
#define FUNCTIONSTR TEXT(FUNCTIONSTR2(__FUNCTION__))

class FECCommaLog
{
public:
	inline FECCommaLog&
	operator,(const TCHAR* value)
	{
		for (size_t x = 0; value[x]; x++)
		{
			wos << static_cast<wchar_t>(value[x]);
		}

		return *this;
	}
	
	inline FECCommaLog&
	operator,(const FString& value)
	{
		for (auto ch : value)
		{
			wos << static_cast<wchar_t>(ch);
		}

		return *this;
	}

	inline FECCommaLog&
	operator,(const FText& value)
	{
		for (auto ch : value.ToString())
		{
			wos << static_cast<wchar_t>(ch);
		}

		return *this;
	}

	template <typename T>
	inline FECCommaLog&
	operator,(const T& value)
	{
		wos << value;

		return *this;
	}

	std::wostringstream wos;
};

DECLARE_LOG_CATEGORY_EXTERN(LogEfficiencyChecker, Log, All)

#if PLATFORM_LINUX
#define EC_LOG_Verbosity(verbosity, first, ...) \
	do { \
		FECCommaLog l; \
		l, first __VA_OPT__(,) __VA_ARGS__; \
		const auto Message = l.wos.str(); \
		const auto AnsiStr = StringCast<ANSICHAR>(Message.c_str()); \
		UE_LOG(LogEfficiencyChecker, verbosity, TEXT("%hs"), AnsiStr.Get()); \
	} while (false)
#else
#define EC_LOG_Verbosity(verbosity, first, ...) \
	do { \
		FECCommaLog l; \
		l, first __VA_OPT__(,) __VA_ARGS__; \
		const auto Message = l.wos.str(); \
		UE_LOG(LogEfficiencyChecker, verbosity, TEXT("%s"), Message.c_str()); \
	} while (false)
#endif

#define EC_LOG_Log(first, ...) EC_LOG_Verbosity(Log, first __VA_OPT__(,) __VA_ARGS__)
#define EC_LOG_Display(first, ...) EC_LOG_Verbosity(Display, first __VA_OPT__(,) __VA_ARGS__)
#define EC_LOG_Warning(first, ...) EC_LOG_Verbosity(Warning, first __VA_OPT__(,) __VA_ARGS__)
#define EC_LOG_Error(first, ...) EC_LOG_Verbosity(Error, first __VA_OPT__(,) __VA_ARGS__)

#define IS_EC_LOG_LEVEL(level) (AEfficiencyCheckerConfiguration::GetLogLevelECM() > 0 && AEfficiencyCheckerConfiguration::GetLogLevelECM() >= static_cast<int32>(level))

#define EC_LOG_Log_Condition(first, ...) do { if (IS_EC_LOG_LEVEL(ELogVerbosity::Log)) { EC_LOG_Log(first __VA_OPT__(,) __VA_ARGS__); } } while (false)
#define EC_LOG_Display_Condition(first, ...) do { if (IS_EC_LOG_LEVEL(ELogVerbosity::Display)) { EC_LOG_Display(first __VA_OPT__(,) __VA_ARGS__); } } while (false)
#define EC_LOG_Warning_Condition(first, ...) do { if (IS_EC_LOG_LEVEL(ELogVerbosity::Warning)) { EC_LOG_Warning(first __VA_OPT__(,) __VA_ARGS__); } } while (false)
#define EC_LOG_Error_Condition(first, ...) do { if (IS_EC_LOG_LEVEL(ELogVerbosity::Error)) { EC_LOG_Error(first __VA_OPT__(,) __VA_ARGS__); } } while (false)

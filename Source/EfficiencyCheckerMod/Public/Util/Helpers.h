#pragma once

#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"
#include "Templates/SubclassOf.h"

namespace EfficiencyCheckerHelpers
{
	template <typename T>
	TSubclassOf<T> GetClassPropertyValue(const UObject* Object, const FName PropertyName)
	{
		if (!IsValid(Object))
		{
			return nullptr;
		}

		const FClassProperty* ClassProperty = FindFProperty<FClassProperty>(Object->GetClass(), PropertyName);
		if (!ClassProperty)
		{
			return nullptr;
		}

		return TSubclassOf<T>(Cast<UClass>(ClassProperty->GetObjectPropertyValue_InContainer(Object)));
	}
}

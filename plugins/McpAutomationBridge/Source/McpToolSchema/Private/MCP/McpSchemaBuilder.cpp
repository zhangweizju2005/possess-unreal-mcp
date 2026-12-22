// McpSchemaBuilder.cpp — Fluent builder for MCP tool inputSchema JSON

#include "McpVersionCompatibility.h"
#include "MCP/McpSchemaBuilder.h"

FMcpSchemaBuilder::FMcpSchemaBuilder()
	: Properties(MakeShared<FJsonObject>())
{
}

void FMcpSchemaBuilder::AddProperty(const FString& Name, const TSharedPtr<FJsonObject>& PropSchema)
{
	Properties->SetObjectField(Name, PropSchema);
	LastPropertyName = Name;
}

TSharedPtr<FJsonObject> FMcpSchemaBuilder::GetLastProperty() const
{
	if (LastPropertyName.IsEmpty())
	{
		return nullptr;
	}
	const TSharedPtr<FJsonObject>* Found = nullptr;
	if (Properties->TryGetObjectField(LastPropertyName, Found) && Found)
	{
		return *Found;
	}
	return nullptr;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::String(const FString& Name, const FString& Description)
{
	auto Prop = MakeShared<FJsonObject>();
	Prop->SetStringField(TEXT("type"), TEXT("string"));
	if (!Description.IsEmpty())
	{
		Prop->SetStringField(TEXT("description"), Description);
	}
	AddProperty(Name, Prop);
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::StringEnum(const FString& Name,
	const TArray<FString>& Values, const FString& Description)
{
	auto Prop = MakeShared<FJsonObject>();
	Prop->SetStringField(TEXT("type"), TEXT("string"));
	if (!Description.IsEmpty())
	{
		Prop->SetStringField(TEXT("description"), Description);
	}

	TArray<TSharedPtr<FJsonValue>> EnumValues;
	for (const FString& Val : Values)
	{
		EnumValues.Add(MakeShared<FJsonValueString>(Val));
	}
	Prop->SetArrayField(TEXT("enum"), EnumValues);

	AddProperty(Name, Prop);
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::StringConst(const FString& Name, const FString& ConstValue)
{
	auto Prop = MakeShared<FJsonObject>();
	Prop->SetStringField(TEXT("type"), TEXT("string"));
	Prop->SetStringField(TEXT("const"), ConstValue);
	AddProperty(Name, Prop);
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::Number(const FString& Name, const FString& Description)
{
	auto Prop = MakeShared<FJsonObject>();
	Prop->SetStringField(TEXT("type"), TEXT("number"));
	if (!Description.IsEmpty())
	{
		Prop->SetStringField(TEXT("description"), Description);
	}
	AddProperty(Name, Prop);
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::Bool(const FString& Name, const FString& Description)
{
	auto Prop = MakeShared<FJsonObject>();
	Prop->SetStringField(TEXT("type"), TEXT("boolean"));
	if (!Description.IsEmpty())
	{
		Prop->SetStringField(TEXT("description"), Description);
	}
	AddProperty(Name, Prop);
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::Integer(const FString& Name, const FString& Description)
{
	auto Prop = MakeShared<FJsonObject>();
	Prop->SetStringField(TEXT("type"), TEXT("integer"));
	if (!Description.IsEmpty())
	{
		Prop->SetStringField(TEXT("description"), Description);
	}
	AddProperty(Name, Prop);
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::Object(const FString& Name, const FString& Description,
	TFunction<void(FMcpSchemaBuilder&)> SubBuilder)
{
	auto Prop = MakeShared<FJsonObject>();
	Prop->SetStringField(TEXT("type"), TEXT("object"));
	if (!Description.IsEmpty())
	{
		Prop->SetStringField(TEXT("description"), Description);
	}

	if (SubBuilder)
	{
		FMcpSchemaBuilder Sub;
		SubBuilder(Sub);
		Prop->SetObjectField(TEXT("properties"), Sub.Properties);
		if (Sub.RequiredFields.Num() > 0)
		{
			TArray<TSharedPtr<FJsonValue>> Req;
			for (const FString& RequiredName : Sub.RequiredFields)
			{
				Req.Add(MakeShared<FJsonValueString>(RequiredName));
			}
			Prop->SetArrayField(TEXT("required"), Req);
		}
	}

	AddProperty(Name, Prop);
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::Array(const FString& Name, const FString& Description,
	const FString& ItemType)
{
	auto Prop = MakeShared<FJsonObject>();
	Prop->SetStringField(TEXT("type"), TEXT("array"));
	if (!Description.IsEmpty())
	{
		Prop->SetStringField(TEXT("description"), Description);
	}

	auto Items = MakeShared<FJsonObject>();
	Items->SetStringField(TEXT("type"), ItemType);
	Prop->SetObjectField(TEXT("items"), Items);

	AddProperty(Name, Prop);
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::ArrayOfObjects(const FString& Name,
	const FString& Description, TFunction<void(FMcpSchemaBuilder&)> ItemBuilder)
{
	auto Prop = MakeShared<FJsonObject>();
	Prop->SetStringField(TEXT("type"), TEXT("array"));
	if (!Description.IsEmpty())
	{
		Prop->SetStringField(TEXT("description"), Description);
	}

	auto Items = MakeShared<FJsonObject>();
	Items->SetStringField(TEXT("type"), TEXT("object"));
	if (ItemBuilder)
	{
		FMcpSchemaBuilder Sub;
		ItemBuilder(Sub);
		Items->SetObjectField(TEXT("properties"), Sub.Properties);
		if (Sub.RequiredFields.Num() > 0)
		{
			TArray<TSharedPtr<FJsonValue>> Req;
			for (const FString& RequiredName : Sub.RequiredFields)
			{
				Req.Add(MakeShared<FJsonValueString>(RequiredName));
			}
			Items->SetArrayField(TEXT("required"), Req);
		}
	}
	Prop->SetObjectField(TEXT("items"), Items);

	AddProperty(Name, Prop);
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::Required(const TArray<FString>& Names)
{
	for (const FString& Name : Names)
	{
		RequiredFields.AddUnique(Name);
	}
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::ClearRequired()
{
	RequiredFields.Empty();
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::RequiredAnyOf(const TArray<FString>& GroupMemberNames)
{
	// Side-channel only: recorded for McpDeriveDecl(), never written by Build().
	RequiredGroups.Add(GroupMemberNames);
	return *this;
}

TSharedPtr<FJsonObject> FMcpSchemaBuilder::Build() const
{
	auto Schema = MakeShared<FJsonObject>();
	Schema->SetStringField(TEXT("type"), TEXT("object"));
	Schema->SetObjectField(TEXT("properties"), Properties);

	if (RequiredFields.Num() > 0)
	{
		TArray<TSharedPtr<FJsonValue>> Req;
		for (const FString& Name : RequiredFields)
		{
			Req.Add(MakeShared<FJsonValueString>(Name));
		}
		Schema->SetArrayField(TEXT("required"), Req);
	}

	return Schema;
}

// --- constraint methods ----------------------------------------------------

FMcpSchemaBuilder& FMcpSchemaBuilder::Enum(const TArray<FString>& Values)
{
	if (auto Prop = GetLastProperty())
	{
		TArray<TSharedPtr<FJsonValue>> EnumValues;
		for (const FString& Value : Values)
		{
			EnumValues.Add(MakeShared<FJsonValueString>(Value));
		}
		Prop->SetArrayField(TEXT("enum"), EnumValues);
	}
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::Minimum(double Value)
{
	if (auto Prop = GetLastProperty())
	{
		Prop->SetNumberField(TEXT("minimum"), Value);
	}
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::Maximum(double Value)
{
	if (auto Prop = GetLastProperty())
	{
		Prop->SetNumberField(TEXT("maximum"), Value);
	}
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::Default(const FString& Value)
{
	if (auto Prop = GetLastProperty())
	{
		Prop->SetStringField(TEXT("default"), Value);
	}
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::Default(const TCHAR* Value)
{
	return Default(FString(Value ? Value : TEXT("")));
}

FMcpSchemaBuilder& FMcpSchemaBuilder::Default(double Value)
{
	if (auto Prop = GetLastProperty())
	{
		Prop->SetNumberField(TEXT("default"), Value);
	}
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::Default(bool Value)
{
	if (auto Prop = GetLastProperty())
	{
		Prop->SetBoolField(TEXT("default"), Value);
	}
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::Items(TFunction<void(FMcpSchemaBuilder&)> ItemBuilder)
{
	if (auto Prop = GetLastProperty())
	{
		FMcpSchemaBuilder Sub;
		if (ItemBuilder)
		{
			ItemBuilder(Sub);
		}
		auto ItemsObj = MakeShared<FJsonObject>();
		ItemsObj->SetStringField(TEXT("type"), TEXT("object"));
		ItemsObj->SetObjectField(TEXT("properties"), Sub.Properties);
		if (Sub.RequiredFields.Num() > 0)
		{
			TArray<TSharedPtr<FJsonValue>> Req;
			for (const FString& Name : Sub.RequiredFields)
			{
				Req.Add(MakeShared<FJsonValueString>(Name));
			}
			ItemsObj->SetArrayField(TEXT("required"), Req);
		}
		Prop->SetObjectField(TEXT("items"), ItemsObj);
	}
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::AdditionalProperties(bool bAllowed)
{
	if (auto Prop = GetLastProperty())
	{
		Prop->SetBoolField(TEXT("additionalProperties"), bAllowed);
	}
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::NameLike(bool bEnabled)
{
	if (auto Prop = GetLastProperty())
	{
		Prop->SetBoolField(TEXT("x-mcp-nameLike"), bEnabled);
		if (bEnabled)
		{
			if (!Prop->HasField(TEXT("maxLength")))
			{
				Prop->SetNumberField(TEXT("maxLength"), 960);
			}
		}
	}
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::MaxLength(int32 Length)
{
	if (auto Prop = GetLastProperty())
	{
		if (Length > 0)
		{
			Prop->SetNumberField(TEXT("maxLength"), Length);
		}
		else
		{
			Prop->RemoveField(TEXT("maxLength"));
		}
	}
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::VectorShape(EMcpVectorShape Shape)
{
	if (auto Prop = GetLastProperty())
	{
		const TCHAR* ShapeName = TEXT("none");
		switch (Shape)
		{
		case EMcpVectorShape::Vector:   ShapeName = TEXT("vector"); break;
		case EMcpVectorShape::Vector2D: ShapeName = TEXT("vector2d"); break;
		case EMcpVectorShape::Rotator:  ShapeName = TEXT("rotator"); break;
		default: break;
		}
		Prop->SetStringField(TEXT("x-mcp-vectorShape"), ShapeName);
	}
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::IntRange(double Min, double Max)
{
	if (auto Prop = GetLastProperty())
	{
		TArray<TSharedPtr<FJsonValue>> Range;
		Range.Add(MakeShared<FJsonValueNumber>(Min));
		Range.Add(MakeShared<FJsonValueNumber>(Max));
		Prop->SetArrayField(TEXT("x-mcp-intRange"), Range);
	}
	return *this;
}

FMcpSchemaBuilder& FMcpSchemaBuilder::AliasOf(const FString& ParamName)
{
	if (auto Prop = GetLastProperty())
	{
		Prop->SetStringField(TEXT("x-mcp-aliasOf"), ParamName);
	}
	return *this;
}

//! PipeWire format/buffer params for a DMA-BUF video stream: the EnumFormat offer with a
//! modifier list, the modifier fixation step, and the Buffers param.

use libspa::param::ParamType;
use libspa::param::format::{FormatProperties, MediaSubtype, MediaType};
use libspa::param::video::VideoFormat;
use libspa::pod::deserialize::PodDeserializer;
use libspa::pod::serialize::PodSerializer;
use libspa::pod::{ChoiceValue, Object, Pod, Property, PropertyFlags, Value};
use libspa::utils::{Choice, ChoiceEnum, ChoiceFlags, Fraction, Id, Rectangle, SpaTypes};

/// An EnumFormat for DMA-BUF: `mods` as a MANDATORY choice (DONT_FIXATE while there is more
/// than one), size fixed when given.
pub fn enum_format(fmt: VideoFormat, mods: &[u64], size: Option<Rectangle>) -> Object {
    let modifier = if let [m] = mods {
        Property {
            key: FormatProperties::VideoModifier.as_raw(),
            flags: PropertyFlags::MANDATORY,
            value: Value::Long(*m as i64),
        }
    } else {
        Property {
            key: FormatProperties::VideoModifier.as_raw(),
            flags: PropertyFlags::MANDATORY | PropertyFlags::DONT_FIXATE,
            value: Value::Choice(ChoiceValue::Long(Choice(
                ChoiceFlags::empty(),
                ChoiceEnum::Enum {
                    default: mods[0] as i64,
                    alternatives: mods.iter().map(|&m| m as i64).collect(),
                },
            ))),
        }
    };
    let size = match size {
        Some(s) => Value::Rectangle(s),
        None => Value::Choice(ChoiceValue::Rectangle(Choice(
            ChoiceFlags::empty(),
            ChoiceEnum::Range {
                default: Rectangle {
                    width: 2560,
                    height: 1440,
                },
                min: Rectangle {
                    width: 1,
                    height: 1,
                },
                max: Rectangle {
                    width: 8192,
                    height: 8192,
                },
            },
        ))),
    };
    Object {
        type_: SpaTypes::ObjectParamFormat.as_raw(),
        id: ParamType::EnumFormat.as_raw(),
        properties: vec![
            Property::new(
                FormatProperties::MediaType.as_raw(),
                Value::Id(Id(MediaType::Video.as_raw())),
            ),
            Property::new(
                FormatProperties::MediaSubtype.as_raw(),
                Value::Id(Id(MediaSubtype::Raw.as_raw())),
            ),
            Property::new(
                FormatProperties::VideoFormat.as_raw(),
                Value::Id(Id(fmt.as_raw())),
            ),
            modifier,
            Property::new(FormatProperties::VideoSize.as_raw(), size),
            Property::new(
                FormatProperties::VideoFramerate.as_raw(),
                Value::Choice(ChoiceValue::Fraction(Choice(
                    ChoiceFlags::empty(),
                    ChoiceEnum::Range {
                        default: Fraction { num: 60, denom: 1 },
                        min: Fraction { num: 0, denom: 1 },
                        max: Fraction {
                            num: 1000,
                            denom: 1,
                        },
                    },
                ))),
            ),
        ],
    }
}

pub fn serialize(obj: &Object) -> Vec<u8> {
    PodSerializer::serialize(
        std::io::Cursor::new(Vec::new()),
        &Value::Object(obj.clone()),
    )
    .expect("pod serialization into a Vec can't fail")
    .0
    .into_inner()
}

/// The modifier choices left in a Format param.
pub fn modifier_choices(param: &Pod) -> Vec<u64> {
    let Ok((_, Value::Object(obj))) = PodDeserializer::deserialize_any_from(param.as_bytes())
    else {
        return vec![];
    };
    let key = FormatProperties::VideoModifier.as_raw();
    match obj
        .properties
        .iter()
        .find(|p| p.key == key)
        .map(|p| &p.value)
    {
        Some(Value::Long(m)) => vec![*m as u64],
        Some(Value::Choice(ChoiceValue::Long(Choice(
            _,
            ChoiceEnum::Enum { alternatives, .. },
        )))) => alternatives.iter().map(|&m| m as u64).collect(),
        Some(Value::Choice(ChoiceValue::Long(Choice(_, ChoiceEnum::None(m))))) => vec![*m as u64],
        _ => vec![],
    }
}

/// Buffers param: DMA-BUF only.
pub fn dmabuf_buffers() -> Vec<u8> {
    serialize(&Object {
        type_: SpaTypes::ObjectParamBuffers.as_raw(),
        id: ParamType::Buffers.as_raw(),
        properties: vec![
            Property::new(
                libspa::sys::SPA_PARAM_BUFFERS_buffers,
                Value::Choice(ChoiceValue::Int(Choice(
                    ChoiceFlags::empty(),
                    ChoiceEnum::Range {
                        default: 8,
                        min: 2,
                        max: 16,
                    },
                ))),
            ),
            Property::new(
                libspa::sys::SPA_PARAM_BUFFERS_dataType,
                Value::Int(1 << libspa::sys::SPA_DATA_DmaBuf),
            ),
        ],
    })
}

/// EnumFormat pods for each (format, modifiers) offer.
pub fn offers(offers: &[(VideoFormat, Vec<u64>)]) -> Vec<Vec<u8>> {
    offers
        .iter()
        .map(|(fmt, mods)| serialize(&enum_format(*fmt, mods, None)))
        .collect()
}
